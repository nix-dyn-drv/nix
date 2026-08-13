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
 * Also here, since 7b-2a/7b-2b: `NO_NEW_PRIVS`, personality, seccomp and landlock. All
 * four **survive `execve`**, so they could in principle stay on the pre-exec side --- and
 * did, until the pre-exec stage began sharing the daemon's address space (`CLONE_VM`).
 * From that point an allocation there is daemon heap corruption, and `seccomp_init` and
 * `landlock_create_ruleset` both allocate. So the *decision* stays in the daemon, where
 * it needs `NIX_LOCAL_SYSTEM`, `utsname`, libseccomp and a logger, and only the
 * *installation* happens here, with bare `prctl` and raw syscalls.
 *
 * That also puts them back in the classic order: after `pivot_root`, before the
 * credentials drop.
 *
 * ## If the sandbox policy ever needs to change, extend this program
 *
 * The direction this split moves in is one-way: **into here**.
 *
 * Personality and `NO_NEW_PRIVS` are free to sit on either side; they are inherited and
 * sticky, and nothing the setup does depends on them.
 *
 * seccomp and landlock are not, which is the other reason they belong here. A filter
 * installed before the exec applies to *this program too*, and the only reason a pre-exec
 * install ever worked is that nix's filter is permissive enough to allow `mount`,
 * `pivot_root` and `setuid` --- a property of the present policy, not a guarantee. Any
 * policy that tightens (a stricter default, a per-derivation filter, a landlock ruleset
 * covering filesystem access) must be installed here, as late as possible, because a
 * pre-exec install would forbid the very work that has to happen in between.
 *
 * Do **not** reach for libseccomp or libcap to do it: linking them here reopens the cost
 * that `dependencies : []` exists to prevent. Compile in the daemon (`seccomp_export_bpf`),
 * carry the result through the spec as opaque bytes or a flag, and install it with a raw
 * syscall. The arena already carries arbitrary bytes, embedded NULs and all.
 *
 * Note that credentials go through ordinary glibc here. The raw-syscall rule applies to
 * the clone child, which shares the daemon's address space; this process does not --- it
 * is single-threaded with an address space of its own.
 */

#include "nix/store/build/builder-launch-spec.hh"
#include "nix/store/build/sandbox-mount.hh"

#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <limits.h>
#include <net/if.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/syscall.h>
#include <grp.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/personality.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

/* Landlock, guarded the way libstore's `DO_LANDLOCK` is but without reaching for
   `store-config-private.hh` --- this program includes no libstore headers. Both sides are
   compiled from the same tree against the same kernel headers, so the two guards agree;
   if they ever disagree the spec-set-but-cannot-apply case below refuses to run rather
   than silently dropping a sandbox restriction. */
#if __has_include(<linux/landlock.h>)
#  include <linux/landlock.h>
#endif
#if defined(LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET) && defined(__NR_landlock_create_ruleset) \
    && defined(__NR_landlock_restrict_self)
#  define LAUNCH_DO_LANDLOCK 1
#else
#  define LAUNCH_DO_LANDLOCK 0
#endif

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
    /* Messages that already carry their own "error:" prefix are libstore-shaped
       diagnostics being reproduced verbatim; everything else is a launcher problem and
       says so. */
    if (std::strncmp(what, "error:", 6) != 0) {
        const char prefix[] = "nix-launch-builder: ";
        (void) !write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
    }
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
 * Surrender every capability, including the ambient set, before the builder runs.
 *
 * **This is not tidying up, it is the sandbox.** The daemon raises the full ambient set
 * so that `CAP_SYS_ADMIN` survives the `execve` into this program --- without it the
 * mounts below fail with EPERM. But ambient capabilities are inherited across `execve`
 * *and* survive `setuid` whenever neither the old nor the new uid is 0, which is exactly
 * our case: overflow uid to the sandbox uid. Left in place, the builder would inherit
 * `CAP_DAC_OVERRIDE` and walk straight through the read-only `/etc`, among everything
 * else the mode bits are supposed to stop.
 *
 * The functional suite catches this (`linux-sandbox.sh`'s etc-write case), which is worth
 * remembering: nothing about the build succeeding would have looked wrong.
 *
 * Must run *after* `setuid`, which needs `CAP_SETUID` to get from the overflow uid to the
 * sandbox uid in the first place.
 */
bool dropCapabilities()
{
    static constexpr uint32_t LINUX_CAPABILITY_VERSION_3 = 0x20080522;
    static constexpr uint32_t LINUX_CAPABILITY_U32S_3 = 2;

    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) == -1 && errno != EINVAL)
        return false;

    struct
    {
        uint32_t version;
        int pid;
    } header = {LINUX_CAPABILITY_VERSION_3, 0};

    /* All zero: nothing effective, permitted or inheritable. */
    struct
    {
        uint32_t effective, permitted, inheritable;
    } data[LINUX_CAPABILITY_U32S_3] = {};

    return syscall(SYS_capset, &header, data) != -1;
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

    /* Only when asked. Inside a user namespace the parent typically writes "deny" to
       /proc/<pid>/setgroups, which makes the call fail with EPERM --- and the sandboxed
       path has already dropped supplementary groups before the namespace existed, so
       there is nothing to do. An empty list is not the same as not asking. */
    if (spec.getU64(Field::SetSupplementaryGids).value_or(0)) {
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
    }
    if (setgid(static_cast<gid_t>(*gid)) == -1)
        return false;
    if (setuid(static_cast<uid_t>(*uid)) == -1)
        return false;

    if (prctl(PR_SET_PDEATHSIG, oldDeathSignal) == -1)
        return false;

    if (!dropCapabilities())
        return false;

    /* Reparented while we were dropping privilege: the daemon is gone and nothing will
       ever reap us. */
    if (oldDeathSignal && getppid() != parentPid)
        raise(oldDeathSignal);

    return true;
}

/**
 * Detail for a sandbox setup failure, when there is more to say than `errno`.
 *
 * Bind-mount failures in particular are driven by `extra-sandbox-paths`, which is user
 * input, so "Operation not permitted" is not a usable diagnosis --- and the functional
 * suite greps for the specific wording. Both pointers are string literals or borrow from
 * the launch-spec mapping, which outlives the process.
 */
const char * setupErrorWhat = nullptr;
const char * setupErrorPath = nullptr;

/** `mkdir -p` relative to a directory descriptor. Existing directories are fine. */
bool makeDirs(int rootFd, const char * path)
{
    char buf[PATH_MAX];
    size_t len = std::strlen(path);
    if (len >= sizeof(buf))
        return (errno = ENAMETOOLONG), false;
    std::memcpy(buf, path, len + 1);

    for (size_t i = 0; i <= len; ++i) {
        if (buf[i] != '/' && buf[i] != '\0')
            continue;
        char saved = buf[i];
        buf[i] = '\0';
        if (buf[0] && mkdirat(rootFd, buf, 0777) == -1 && errno != EEXIST)
            return false;
        buf[i] = saved;
    }

    return true;
}

/**
 * `mount(2)` onto a path inside the chroot.
 *
 * The target is built from the root's own path rather than `/proc/self/fd`, because at
 * this point procfs is not yet mounted inside the sandbox and the host's may not be
 * reachable by the time some of these run.
 */
bool mountAt(
    const char * root, const char * relTarget, const char * source, const char * type, unsigned long flags,
    const char * data)
{
    char target[PATH_MAX];
    if (::snprintf(target, sizeof(target), "%s/%s", root, relTarget) >= static_cast<int>(sizeof(target)))
        return (errno = ENAMETOOLONG), false;
    return mount(source, target, type, flags, data) != -1;
}

/**
 * Build the chroot: mounts, then `pivot_root`.
 *
 * Ordering here is load-bearing and matches `ChrootLinuxDerivationBuilder::enterChroot`
 * exactly. In particular the store subtree is made `MS_SHARED` *before* the
 * `unshare(CLONE_NEWNS)` below, which is what lets the daemon's `addDependency` --- i.e.
 * recursive-nix --- make paths appear inside a sandbox that has already pivoted. The
 * parent captures this namespace while we are still blocked on the sync byte; if this
 * function ever runs before that read, recursive-nix breaks silently.
 */
bool enterChroot(const View & spec)
{
    const char * chrootRootDir = spec.getCString(Field::ChrootRootDir);

    if (spec.getU64(Field::PrivateNetwork).value_or(0)) {
        /* Bring up loopback. A sandboxed build gets a private network namespace, in
           which even localhost is down until someone does this. */
        int sock = socket(PF_INET, SOCK_DGRAM, IPPROTO_IP);
        if (sock == -1)
            return false;

        struct ifreq ifr = {};
        std::strncpy(ifr.ifr_name, "lo", sizeof(ifr.ifr_name) - 1);
        ifr.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
        int rc = ioctl(sock, SIOCSIFFLAGS, &ifr);
        close(sock);
        if (rc == -1)
            return false;
    }

    /* Fixed values, so that the hostname is not a source of impurity. */
    if (sethostname("localhost", sizeof("localhost") - 1) == -1)
        return false;
    if (setdomainname("(none)", sizeof("(none)") - 1) == -1)
        return false;

    /* Make everything private first. Even inside a private mount namespace, mounting on
       top of a shared subtree propagates outward; MS_PRIVATE is local to the namespace,
       so this does not affect the host. */
    if (mount(nullptr, "/", nullptr, MS_PRIVATE | MS_REC, nullptr) == -1)
        return false;

    /* Bind the chroot to itself so it counts as a separate filesystem, which pivot_root
       requires. */
    if (mount(chrootRootDir, chrootRootDir, nullptr, MS_BIND, nullptr) == -1)
        return false;

    /* Marking chrootRootDir itself MS_SHARED makes pivot_root fail with EINVAL --- the
       original comment says "Don't know why" and neither do we --- so only the store
       subtree is shared. That is the channel recursive-nix uses. */
    const char * chrootStoreDir = spec.getCString(Field::ChrootStoreDir);
    if (!chrootStoreDir)
        return false;
    if (mount(chrootStoreDir, chrootStoreDir, nullptr, MS_BIND, nullptr) == -1)
        return false;
    if (mount(nullptr, chrootStoreDir, nullptr, MS_SHARED, nullptr) == -1)
        return false;

    int rootFd = open(chrootRootDir, O_DIRECTORY | O_CLOEXEC);
    if (rootFd == -1)
        return false;

    auto dirs = spec.getStringList(Field::CreateDirs);
    for (uint32_t i = 0; i < dirs.size(); ++i) {
        const char * dir = dirs.cstr(i);
        if (!dir || !makeDirs(rootFd, dir)) {
            close(rootFd);
            return false;
        }
    }

    auto linkPaths = spec.getStringList(Field::SymlinkPaths);
    auto linkTargets = spec.getStringList(Field::SymlinkTargets);
    for (uint32_t i = 0; i < linkPaths.size(); ++i) {
        const char * path = linkPaths.cstr(i);
        const char * target = linkTargets.cstr(i);
        if (!path || !target || symlinkat(target, rootFd, path) == -1) {
            close(rootFd);
            return false;
        }
    }

    auto sources = spec.getStringList(Field::MountSources);
    auto targets = spec.getStringList(Field::MountTargets);
    auto optional = spec.getU64List(Field::MountOptional);

    if (targets.size() != sources.size() || optional.size() != sources.size()) {
        close(rootFd);
        errno = EINVAL;
        return false;
    }

    for (uint32_t i = 0; i < sources.size(); ++i) {
        const char * source = sources.cstr(i);
        const char * target = targets.cstr(i);
        if (!source || !target) {
            close(rootFd);
            errno = EINVAL;
            return false;
        }
        auto err = nix::sandboxMount::bindPath(rootFd, source, target, optional[i].value_or(0) != 0);
        if (err) {
            close(rootFd);
            setupErrorWhat = err.what;
            setupErrorPath = err.path;
            errno = err.errNo;
            return false;
        }
    }

    /* A fresh procfs, so the builder sees only its own PID namespace. */
    if (!mountAt(chrootRootDir, "proc", "none", "proc", 0, nullptr)) {
        close(rootFd);
        return false;
    }

    if (spec.getU64(Field::MountSysfs).value_or(0)) {
        if (!makeDirs(rootFd, "sys") || !mountAt(chrootRootDir, "sys", "none", "sysfs", 0, nullptr)) {
            close(rootFd);
            return false;
        }
    }

    /* A private tmpfs on /dev/shm, so whatever the builder leaves there goes away with
       the namespace. */
    if (access("/dev/shm", F_OK) == 0) {
        const char * size = spec.getCString(Field::SandboxShmSize);
        char options[64];
        ::snprintf(options, sizeof(options), "size=%s", size ? size : "50%");
        if (!mountAt(chrootRootDir, "dev/shm", "none", "tmpfs", 0, options)) {
            close(rootFd);
            return false;
        }
    }

    if (spec.getU64(Field::MountDevPts).value_or(0)) {
        if (mountAt(chrootRootDir, "dev/pts", "none", "devpts", 0, "newinstance,mode=0620")) {
            if (symlinkat("/dev/pts/ptmx", rootFd, "dev/ptmx") == -1 && errno != EEXIST) {
                close(rootFd);
                return false;
            }
            /* Some kernels create it with mode 0; best-effort. */
            (void) !fchmodat(rootFd, "dev/pts/ptmx", 0666, 0);
        } else if (errno == EINVAL) {
            /* No CONFIG_DEVPTS_MULTIPLE_INSTANCES: share the host's instead. */
            if (nix::sandboxMount::bindPath(rootFd, "/dev/pts", "dev/pts", false)
                || nix::sandboxMount::bindPath(rootFd, "/dev/ptmx", "dev/ptmx", false)) {
                close(rootFd);
                return false;
            }
        } else {
            close(rootFd);
            return false;
        }
    }

    if (spec.getU64(Field::MakeEtcReadOnly).value_or(0))
        (void) !fchmodat(rootFd, "etc", 0555, 0);

    close(rootFd);

    /* Now split off a private mount namespace for the pivot. The one we leave behind ---
       which the parent is holding an fd to --- keeps the host's filesystem visible, and
       the MS_SHARED store above propagates into this new one. Without that split,
       addDependency's setns would land in a namespace whose root is the sandbox, with no
       way to reach the host store. */
    if (unshare(CLONE_NEWNS) == -1)
        return false;

    /* So that /proc/self/cgroup reads as '/' rather than the daemon's cgroup. */
    if (spec.getU64(Field::UnshareCgroup).value_or(0) && unshare(CLONE_NEWCGROUP) == -1)
        return false;

    if (chdir(chrootRootDir) == -1)
        return false;
    if (mkdir("real-root", 0500) == -1)
        return false;
    if (::syscall(SYS_pivot_root, ".", "real-root") == -1)
        return false;
    if (chroot(".") == -1)
        return false;
    if (umount2("real-root", MNT_DETACH) == -1)
        return false;
    if (rmdir("real-root") == -1)
        return false;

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

    /* A chroot spec means the parent still has work to do before we may touch anything:
       it writes our uid/gid maps, and it captures this process's mount namespace for
       recursive-nix's addDependency. Both must happen while we are still in the namespace
       we were cloned into, so BLOCK HERE FIRST. Nothing above this point may mount,
       unshare, or depend on the uid mapping. */
    if (auto syncFd = spec.getU64(Field::SyncReadFd)) {
        char go = 0;
        ssize_t n = read(static_cast<int>(*syncFd), &go, 1);
        if (n != 1 || go != '1')
            fail("parent did not signal that the sandbox is ready", exitSetupFailed);
        close(static_cast<int>(*syncFd));
    }

    if (spec.getCString(Field::ChrootRootDir)) {
        errno = 0;
        if (!enterChroot(spec)) {
            if (setupErrorWhat) {
                /* Formatted the way libstore's own SysError would render it, prefix and
                   all. These are `extra-sandbox-paths` rejections: they are what the
                   operator sees when a sandbox path is wrong, and the functional suite
                   greps for the exact wording. Moving the code must not change the
                   diagnostic. */
                char message[PATH_MAX + 256];
                char quoted[PATH_MAX + 4];
                ::snprintf(quoted, sizeof(quoted), "'%s'", setupErrorPath ? setupErrorPath : "unknown");
                char format[256];
                ::snprintf(format, sizeof(format), "error: %s", setupErrorWhat);
                ::snprintf(message, sizeof(message), format, quoted);
                fail(message, exitSetupFailed);
            }
            fail("cannot set up the sandbox", exitSetupFailed);
        }
    }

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

    /* Personality / NO_NEW_PRIVS / seccomp / landlock (7b-2a, 7b-2b): DECIDED
       daemon-side and carried as flags plus a pre-compiled BPF program,
       INSTALLED here with bare syscalls — this binary links libc alone, which
       is exactly why the compile cannot happen here. Placement restores the
       classic ordering (after pivot_root, before the credentials drop).
       Installing the filter without NO_NEW_PRIVS relies on the ambient
       CAP_SYS_ADMIN we still hold from the user namespace, mirroring
       libseccomp's CTL_NNP=0 load. All four fields absent => an old daemon
       applied them before exec. */
    if (auto pers = spec.getU64(Field::PersonalityFlags)) {
        if (*pers & 1) {
            errno = 0;
            if (personality(PER_LINUX32) == -1)
                fail("cannot set 32-bit personality", exitSetupFailed);
        }
        if (*pers & 2) {
            int cur = personality(0xffffffff);
            if (cur != -1)
                personality(cur | 0x0020000 /* UNAME26 */);
        }
        if (*pers & 4) {
            int cur = personality(0xffffffff);
            if (cur != -1)
                personality(cur | ADDR_NO_RANDOMIZE);
        }
    }

    if (spec.getU64(Field::NoNewPrivs).value_or(0)) {
        errno = 0;
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == -1)
            fail("cannot set PR_SET_NO_NEW_PRIVS", exitSetupFailed);
    }

    if (auto bpf = spec.getString(Field::SeccompBpf)) {
        if (bpf->empty() || bpf->size() % sizeof(struct sock_filter) != 0)
            fail("launch spec has a malformed seccomp program", exitBadSpec);
        struct sock_fprog prog;
        prog.len = static_cast<unsigned short>(bpf->size() / sizeof(struct sock_filter));
        /* The kernel copies the program out of user memory; it does not
           require the pointer to be aligned, so the arena bytes are usable
           in place. */
        prog.filter = reinterpret_cast<struct sock_filter *>(const_cast<char *>(bpf->data()));
        errno = 0;
        if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) == -1)
            fail("cannot install the seccomp filter", exitSetupFailed);
    }

    /* Landlock, after seccomp because that is the order `enterChroot` used. nix's filter
       is default-allow, so it does not block the two syscalls below; a filter that denied
       them would have to move this above it.

       The daemon probed the ABI version and reduced the whole decision to the `scoped`
       mask, because that mask *is* the whole ruleset --- there are no filesystem rules to
       carry. Nothing after this point connects to an abstract unix socket, so scoping them
       here costs the setup nothing. */
    if (auto scoped = spec.getU64(Field::LandlockScoped); scoped.value_or(0) != 0) {
#if LAUNCH_DO_LANDLOCK
        struct landlock_ruleset_attr attr;
        std::memset(&attr, 0, sizeof(attr));
        attr.scoped = *scoped;

        errno = 0;
        int rulesetFd = (int) syscall(__NR_landlock_create_ruleset, &attr, sizeof(attr), 0);
        if (rulesetFd == -1)
            fail("failed to create a landlock ruleset", exitSetupFailed);

        int restricted = (int) syscall(__NR_landlock_restrict_self, rulesetFd, 0);
        int restrictErrno = errno;
        close(rulesetFd);

        if (restricted == -1) {
            /* EPERM means `allow-new-privileges` is set and we hold no CAP_SYS_ADMIN, so
               `landlock_restrict_self` has neither of the two things it accepts. libstore
               warned and continued on exactly this errno; anything else was fatal there
               and stays fatal here. */
            if (restrictErrno != EPERM) {
                errno = restrictErrno;
                fail("failed to apply landlock", exitSetupFailed);
            }
            const char warning[] = "warning: setting up landlock: Operation not permitted\n";
            (void) !write(STDERR_FILENO, warning, sizeof(warning) - 1);
        }
#else
        /* Refuse rather than drop a restriction the daemon asked for. Unreachable while
           both sides are built from one tree; a mismatch here is a packaging bug, and
           quietly running an unscoped sandbox is the wrong way to report it. */
        errno = 0;
        fail("launch spec asks for landlock, which this build cannot apply", exitBadSpec);
#endif
    }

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
