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
 * Exec only: map the spec, chdir, exec. The sandbox setup --- mounts, `pivot_root`,
 * seccomp, credentials, and the rendezvous with the parent that recursive-nix depends on
 * --- lands here in a later step.
 */

#include "nix/store/build/builder-launch-spec.hh"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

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

    errno = 0;
    execve(builder, args.data(), env.data());
    fail("cannot execute builder", exitExecFailed);
}
