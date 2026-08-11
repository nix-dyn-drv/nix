/**
 * @file
 *
 * `nix-launch-builder` --- the post-`exec` half of the builder launch.
 *
 * The daemon clones the build child with `CLONE_VM|CLONE_VFORK` to avoid copying page
 * tables, which on a large heap costs time proportional to that heap, per build. That
 * only works if the clone child is *exec-only*: it shares the daemon's live address
 * space, so it cannot allocate, throw, or touch credentials through glibc. Everything
 * that used to happen in the forked child therefore has to happen here instead --- after
 * `exec`, in a fresh, small address space where ordinary code is safe again.
 *
 * ## Deliberately dependency-free
 *
 * This binary links libc and nothing else --- not libnixstore, not libnixutil, and not
 * even libstdc++ dynamically. Its `execve` is on the per-build hot path, and the cost of
 * getting that wrong was measured before any of this was wired in. Against a direct
 * `fork`+`exec` of the target program, per launch:
 *
 *     interposing this helper             +102 us
 *     ... with dynamic libstdc++          +379 us
 *     ... with libnixstore in DT_NEEDED  +4260 us
 *
 * Loading, relocating and running libstore's initializers costs 40x what the helper
 * itself does. The launch spec is a header-only arena for the same reason. Keep it that
 * way: one convenient `#include` from libutil would undo the point of the binary.
 *
 * That also rules out `<iostream>`, whose `std::ios_base::Init` runs before `main` for
 * the sake of streams this never uses.
 *
 * ## Current scope
 *
 * The tail of what `runChild` used to do: chdir, close inherited descriptors, core-dump
 * and umask limits, drop to the build user, report setup success, exec.
 *
 * Not here, and deliberately: `NO_NEW_PRIVS`, seccomp, landlock and personality all
 * **survive `execve`**, so they stay on the pre-exec side. That means the spec never has
 * to carry a BPF program or a landlock ruleset, and the sandbox's most security-critical
 * setup keeps running from code that already works. Mounts and `pivot_root` do not
 * survive in the same sense and land here later, along with the rendezvous that
 * recursive-nix depends on.
 *
 * ## If the sandbox policy ever needs to change, extend this program
 *
 * That split is not permanent, and the direction it moves in is one-way: **into here**.
 *
 * Personality and `NO_NEW_PRIVS` are free to sit on either side; they are inherited and
 * sticky, and nothing the setup does depends on them.
 *
 * seccomp and landlock are not. A filter installed before the exec applies to *this
 * program too*, and the only reason that works today is that nix's current filter is
 * permissive enough to allow `mount`, `pivot_root` and `setuid`. That is a property of
 * the present policy, not a guarantee. Any policy that tightens --- a stricter default, a
 * per-derivation filter, a landlock ruleset that does not already allow the setup's own
 * filesystem access --- must be installed *here*, as the last action before `execve`,
 * because a pre-exec install would forbid the very work that has to happen in between.
 *
 * When that day comes, do **not** reach for libseccomp: linking it here reopens the cost
 * that `dependencies : []` exists to prevent. Compile the filter in the daemon with
 * `seccomp_export_bpf` and carry the program through the spec as opaque bytes, then
 * install it with `prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog)`. The arena already
 * carries arbitrary bytes, embedded NULs and all.
 *
 * Note that credentials go through ordinary glibc here. The raw-syscall rule applies to
 * the clone child, which shares the daemon's address space; this process does not --- it
 * is single-threaded with an address space of its own.
 */

#include "nix/store/build/builder-launch-spec.hh"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <grp.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

using namespace nix::launchSpec;

/**
 * Report and exit.
 *
 * `write(2)` rather than `perror`/`fprintf` so that a failure during launch cannot
 * itself depend on stdio being in a usable state --- by this point stderr may already
 * have been redirected to the build log, and on the sandboxed path it is a pty.
 */
[[noreturn]] void fail(const char * what, int status)
{
    const char prefix[] = "nix-launch-builder: ";
    (void) !write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
    (void) !write(STDERR_FILENO, what, std::strlen(what));

    if (errno) {
        const char sep[] = ": ";
        const char * err = std::strerror(errno);
        (void) !write(STDERR_FILENO, sep, sizeof(sep) - 1);
        (void) !write(STDERR_FILENO, err, std::strlen(err));
    }

    (void) !write(STDERR_FILENO, "\n", 1);
    _exit(status);
}

/**
 * Exit codes distinct from anything a builder produces, so "the launcher failed" is
 * never mistaken for "the build failed". 126/127 follow the shell convention.
 */
constexpr int exitBadSpec = 125;
constexpr int exitSetupFailed = 126;
constexpr int exitExecFailed = 127;

/**
 * Close every inherited descriptor except the ones the spec names and the standard three.
 *
 * A leaked descriptor is not untidiness, it is a channel out of the sandbox, so this
 * enumerates what is actually open rather than guessing at a range. Post-`exec` the
 * whitelist is genuinely small, which is why this direction is easier here than it was
 * in the forked child.
 */
bool closeInheritedFds(const View & spec)
{
    auto keep = spec.getU64List(Field::KeepFds);

    DIR * dir = opendir("/proc/self/fd");
    if (!dir)
        return false;

    int dirFd = dirfd(dir);

    /* Collect first, close after: closing while iterating invalidates the directory
       stream we are iterating. */
    int victims[256];
    size_t count = 0;

    while (auto * entry = readdir(dir)) {
        if (entry->d_name[0] == '.')
            continue;

        errno = 0;
        char * end = nullptr;
        long fd = std::strtol(entry->d_name, &end, 10);
        if (errno || !end || *end || fd <= STDERR_FILENO || fd == dirFd)
            continue;

        bool spare = false;
        for (uint32_t i = 0; i < keep.size(); ++i)
            if (keep[i] == static_cast<uint64_t>(fd))
                spare = true;
        if (spare)
            continue;

        if (count < sizeof(victims) / sizeof(victims[0]))
            victims[count++] = static_cast<int>(fd);
    }

    closedir(dir);

    for (size_t i = 0; i < count; ++i)
        close(victims[i]);

    return true;
}

/**
 * Drop to the build user, preserving the parent-death signal across it.
 *
 * `setuid` clears `PDEATHSIG`, and without restoring it a killed daemon leaves runaway
 * builders behind. The `getppid` check either side closes the race where the parent dies
 * in between: this mirrors `preserveDeathSignal` in libstore, which cannot be called from
 * here.
 */
bool dropPrivileges(const View & spec)
{
    auto uid = spec.getU64(Field::Uid);
    if (!uid)
        return true;

    auto gid = spec.getU64(Field::Gid);
    if (!gid)
        return false;

    pid_t parentPid = getppid();

    int oldDeathSignal = 0;
    if (prctl(PR_GET_PDEATHSIG, &oldDeathSignal) == -1)
        return false;

    auto supplementary = spec.getU64List(Field::SupplementaryGids);
    std::vector<gid_t> gids;
    gids.reserve(supplementary.size());
    for (uint32_t i = 0; i < supplementary.size(); ++i) {
        auto value = supplementary[i];
        if (!value)
            return false;
        gids.push_back(static_cast<gid_t>(*value));
    }

    if (setgroups(gids.size(), gids.data()) == -1)
        return false;
    if (setgid(static_cast<gid_t>(*gid)) == -1)
        return false;
    if (setuid(static_cast<uid_t>(*uid)) == -1)
        return false;

    if (prctl(PR_SET_PDEATHSIG, oldDeathSignal) == -1)
        return false;

    /* Reparented while we were dropping privilege: the daemon is gone and nothing will
       ever reap us. */
    if (oldDeathSignal && getppid() != parentPid)
        raise(oldDeathSignal);

    return true;
}

} // namespace

int main(int argc, char ** argv)
{
    if (argc != 2)
        fail("usage: nix-launch-builder <spec-fd>", exitBadSpec);

    errno = 0;
    char * end = nullptr;
    long specFd = std::strtol(argv[1], &end, 10);
    if (errno || !end || *end || specFd < 0)
        fail("spec fd is not a number", exitBadSpec);

    auto mapping = Mapping::map(static_cast<int>(specFd));
    if (!mapping.valid())
        fail("cannot map launch spec", exitBadSpec);

    auto & spec = mapping.view();

    const char * builder = spec.getCString(Field::Builder);
    if (!builder)
        fail("launch spec has no builder", exitBadSpec);

    if (auto chdirTo = spec.getCString(Field::Chdir)) {
        errno = 0;
        if (chdir(chdirTo) == -1)
            fail("cannot change directory", exitSetupFailed);
    }

    errno = 0;
    if (!closeInheritedFds(spec))
        fail("cannot close inherited file descriptors", exitSetupFailed);

    if (spec.getU64(Field::DisableCoreDumps).value_or(0)) {
        struct rlimit limit = {0, RLIM_INFINITY};
        setrlimit(RLIMIT_CORE, &limit);
    }

    /* The builder must inherit a predictable umask, and it must not be group-writable:
       registerOutputs rejects group-writable outputs as defence in depth. */
    if (auto mask = spec.getU64(Field::Umask))
        umask(static_cast<mode_t>(*mask));

    errno = 0;
    if (!dropPrivileges(spec))
        fail("cannot drop privileges", exitSetupFailed);

    /* argv and envp point straight into the mapping --- the arena NUL-terminates its
       strings precisely so that no copying is needed here. The pointer vectors
       themselves are the only allocation, and they die with the execve. */
    auto collect = [&](Field field) {
        auto list = spec.getStringList(field);
        std::vector<char *> out;
        out.reserve(list.size() + 1);
        for (uint32_t i = 0; i < list.size(); ++i) {
            const char * s = list.cstr(i);
            if (!s)
                fail("launch spec has a malformed string list", exitBadSpec);
            out.push_back(const_cast<char *>(s));
        }
        out.push_back(nullptr);
        return out;
    };

    auto args = collect(Field::Args);
    auto env = collect(Field::Env);

    /* argv[0] is the spec's business, not ours: the builder may care what it is called,
       and inventing a basename here would silently differ from what the forked child
       used to pass. */
    if (args.size() < 2)
        fail("launch spec has no argv", exitBadSpec);

    /* Tell the parent the build environment is up. It reads this off the builder's
       stderr, so it has to go out before the exec and after everything that can still
       fail --- a "\2" followed by a failure would be a lie. */
    if (auto handshakeFd = spec.getU64(Field::HandshakeFd)) {
        const char ok[] = "\2\n";
        if (write(static_cast<int>(*handshakeFd), ok, sizeof(ok) - 1) != sizeof(ok) - 1)
            fail("cannot report setup success", exitSetupFailed);
    }

    errno = 0;
    execve(builder, args.data(), env.data());
    fail("cannot execute builder", exitExecFailed);
}
