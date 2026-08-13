#include "linux-derivation-builder.hh"
#include "derivation-builder-impl.hh"
#include "chroot-derivation-builder.hh"
#include "chroot-linux-derivation-builder.hh"

#include "store-config-private.hh"

#include "nix/store/globals.hh"
#include "nix/store/personality.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/cgroup.hh"
#include "nix/util/linux-namespaces.hh"
#include "nix/util/file-system-at.hh"
#include "nix/util/logging.hh"
#include "nix/util/current-process.hh"
#include "nix/util/serialise.hh"
#include "nix/util/terminal.hh"
#include "nix/store/build/child.hh"
#include "nix/store/build/sandbox-mount.hh"
#include "linux/fchmodat2-compat.hh"

#include <algorithm>
#include <string_view>
#include <cstdint>
#include <atomic>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <sys/mman.h>
#include <sched.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sys/utsname.h>
#include <grp.h>
#include <linux/capability.h>

#if HAVE_SECCOMP
#  include <seccomp.h>
#endif

#define pivot_root(new_root, put_old) (syscall(SYS_pivot_root, new_root, put_old))

/* Polyfill for musl that doesn't have the syscall wrappers. */

#if !HAVE_OPEN_TREE

#  ifndef OPEN_TREE_CLONE
#    define OPEN_TREE_CLONE 1
#  endif

#  ifndef OPEN_TREE_CLOEXEC
#    define OPEN_TREE_CLOEXEC O_CLOEXEC
#  endif

static int open_tree(int dirfd, const char * filename, unsigned int flags)
{
    return ::syscall(__NR_open_tree, dirfd, filename, flags);
}

#endif

#if !HAVE_MOVE_MOUNT

#  ifndef MOVE_MOUNT_F_EMPTY_PATH
#    define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#  endif

#  ifndef MOVE_MOUNT_T_EMPTY_PATH
#    define MOVE_MOUNT_T_EMPTY_PATH 0x00000040
#  endif

static int move_mount(int sourceDirFd, const char * source, int destDirFd, const char * dest, unsigned int flags)
{
    return ::syscall(__NR_move_mount, sourceDirFd, source, destDirFd, dest, flags);
}

#endif

namespace nix {

static const char * raiseAmbientCaps();

#if HAVE_SECCOMP
/* Build the syscall filter and return the live context; the caller releases
   it. Split out of `setupSeccomp` so the same rules can either be LOADED in
   place (the forked-child path) or EXPORTED as BPF bytes for the launch
   helper to install with a bare prctl (7b-2a): once the pre-exec child
   shares the daemon's heap (7b-2b), libseccomp's ~20 allocations on this
   path become deadlock hazards, so the compile must happen daemon-side. */
static scmp_filter_ctx buildSeccompFilter(const LocalSettings & localSettings)
{
    scmp_filter_ctx ctx;

    if (!(ctx = seccomp_init(SCMP_ACT_ALLOW)))
        throw SysError("unable to initialize seccomp mode 2");

    bool built = false;
    Finally cleanup([&]() {
        if (!built)
            seccomp_release(ctx);
    });

    constexpr std::string_view nativeSystem = NIX_LOCAL_SYSTEM;

    if (nativeSystem == "x86_64-linux" && seccomp_arch_add(ctx, SCMP_ARCH_X86) != 0)
        throw SysError("unable to add 32-bit seccomp architecture");

    if (nativeSystem == "x86_64-linux" && seccomp_arch_add(ctx, SCMP_ARCH_X32) != 0)
        throw SysError("unable to add X32 seccomp architecture");

    if (nativeSystem == "aarch64-linux" && seccomp_arch_add(ctx, SCMP_ARCH_ARM) != 0)
        printError(
            "unable to add ARM seccomp architecture; this may result in spurious build failures if running 32-bit ARM processes");

    if (nativeSystem == "mips64-linux" && seccomp_arch_add(ctx, SCMP_ARCH_MIPS) != 0)
        printError("unable to add mips seccomp architecture");

    if (nativeSystem == "mips64-linux" && seccomp_arch_add(ctx, SCMP_ARCH_MIPS64N32) != 0)
        printError("unable to add mips64-*abin32 seccomp architecture");

    if (nativeSystem == "mips64el-linux" && seccomp_arch_add(ctx, SCMP_ARCH_MIPSEL) != 0)
        printError("unable to add mipsel seccomp architecture");

    if (nativeSystem == "mips64el-linux" && seccomp_arch_add(ctx, SCMP_ARCH_MIPSEL64N32) != 0)
        printError("unable to add mips64el-*abin32 seccomp architecture");

    /* Prevent builders from creating setuid/setgid binaries. */
    for (int perm : {S_ISUID, S_ISGID}) {
        if (seccomp_rule_add(
                ctx,
                SCMP_ACT_ERRNO(EPERM),
                SCMP_SYS(chmod),
                1,
                SCMP_A1(SCMP_CMP_MASKED_EQ, (scmp_datum_t) perm, (scmp_datum_t) perm))
            != 0)
            throw SysError("unable to add seccomp rule");

        if (seccomp_rule_add(
                ctx,
                SCMP_ACT_ERRNO(EPERM),
                SCMP_SYS(fchmod),
                1,
                SCMP_A1(SCMP_CMP_MASKED_EQ, (scmp_datum_t) perm, (scmp_datum_t) perm))
            != 0)
            throw SysError("unable to add seccomp rule");

        if (seccomp_rule_add(
                ctx,
                SCMP_ACT_ERRNO(EPERM),
                SCMP_SYS(fchmodat),
                1,
                SCMP_A2(SCMP_CMP_MASKED_EQ, (scmp_datum_t) perm, (scmp_datum_t) perm))
            != 0)
            throw SysError("unable to add seccomp rule");

        if (seccomp_rule_add(
                ctx,
                SCMP_ACT_ERRNO(EPERM),
                NIX_SYSCALL_FCHMODAT2,
                1,
                SCMP_A2(SCMP_CMP_MASKED_EQ, (scmp_datum_t) perm, (scmp_datum_t) perm))
            != 0)
            throw SysError("unable to add seccomp rule");
    }

    /* Prevent builders from using EAs or ACLs. Not all filesystems
       support these, and they're not allowed in the Nix store because
       they're not representable in the NAR serialisation. */
    if (seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(listxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(llistxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(flistxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(getxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(lgetxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(fgetxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(setxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(lsetxattr), 0) != 0
        || seccomp_rule_add(ctx, SCMP_ACT_ERRNO(ENOTSUP), SCMP_SYS(fsetxattr), 0) != 0)
        throw SysError("unable to add seccomp rule");

    if (seccomp_attr_set(ctx, SCMP_FLTATR_CTL_NNP, localSettings.allowNewPrivileges ? 0 : 1) != 0)
        throw SysError("unable to set 'no new privileges' seccomp attribute");

    built = true;
    return ctx;
}
#endif

void setupSeccomp(const LocalSettings & localSettings)
{
    if (!localSettings.filterSyscalls)
        return;

#if HAVE_SECCOMP
    auto ctx = buildSeccompFilter(localSettings);
    Finally cleanup([&]() { seccomp_release(ctx); });

    if (seccomp_load(ctx) != 0)
        throw SysError("unable to load seccomp BPF program");
#else
    throw Error(
        "seccomp is not supported on this platform; "
        "you can bypass this error by setting the option 'filter-syscalls' to false, but note that untrusted builds can then create setuid binaries!");
#endif
}

/* The same filter as raw BPF bytes, for the launch spec (7b-2a). Cached: the
   inputs are per-daemon constants, and the compile is exactly the libseccomp
   allocation work the helper path exists to keep out of the launch window. */
static std::string exportSeccompBpf(const LocalSettings & localSettings)
{
    if (!localSettings.filterSyscalls)
        return {};

#if HAVE_SECCOMP
    static const std::string cached = [&]() -> std::string {
        auto ctx = buildSeccompFilter(localSettings);
        Finally cleanup([&]() { seccomp_release(ctx); });

        AutoCloseFD fd{(int) memfd_create("nix-seccomp-bpf", MFD_CLOEXEC)};
        if (!fd)
            throw SysError("creating memfd for the seccomp BPF export");
        if (seccomp_export_bpf(ctx, fd.get()) != 0)
            throw SysError("exporting the seccomp BPF program");
        if (lseek(fd.get(), 0, SEEK_SET) == -1)
            throw SysError("rewinding the seccomp BPF export");
        std::string bytes;
        char buf[4096];
        ssize_t n;
        while ((n = ::read(fd.get(), buf, sizeof(buf))) > 0)
            bytes.append(buf, n);
        if (n < 0)
            throw SysError("reading the seccomp BPF export");
        /* A BPF program is an array of 8-byte instructions; anything else
           means the export API changed under us. */
        if (bytes.empty() || bytes.size() % 8 != 0)
            throw Error("seccomp BPF export has unexpected size %d", bytes.size());
        return bytes;
    }();
    return cached;
#else
    throw Error(
        "seccomp is not supported on this platform; "
        "you can bypass this error by setting the option 'filter-syscalls' to false, but note that untrusted builds can then create setuid binaries!");
#endif
}

#if DO_LANDLOCK

/* We are using LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET on best-effort basis. There are no glibc wrappers for now. */

static int landlockCreateRuleset(const ::landlock_ruleset_attr * attr, std::size_t size, std::uint32_t flags)
{
    return ::syscall(__NR_landlock_create_ruleset, attr, size, flags);
}

static int landlockRestrictSelf(Descriptor rulesetFd, std::uint32_t flags)
{
    return ::syscall(__NR_landlock_restrict_self, rulesetFd, flags);
}

static int getLandlockAbiVersion()
{
    int abiVersion = landlockCreateRuleset(nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    return abiVersion;
}

#endif

/**
 * The landlock policy, reduced to the one integer that expresses it: the `scoped` mask of
 * the ruleset, or 0 for "apply nothing". There are no filesystem rules, so this really is
 * the whole decision.
 *
 * Split out of `setupLandlock` for the same reason `buildSeccompFilter` was split out of
 * `setupSeccomp` (7b-2a): the *decision* needs an ABI probe and a logger and belongs in
 * the daemon, while the *application* has to happen after `pivot_root` in
 * `nix-launch-builder`, because `landlock_create_ruleset` allocates and the pre-exec stage
 * shares the daemon's heap once 7b-2b is on.
 *
 * Cached: the kernel's landlock ABI version is a per-daemon constant, so probing it per
 * build would be a syscall and a log line for an answer that cannot change.
 */
static uint64_t landlockScopedMask()
{
#if DO_LANDLOCK
    static const uint64_t cached = []() -> uint64_t {
        int abiVersion = getLandlockAbiVersion();
        if (abiVersion >= 6)
            /* All good, we can use LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET. See
               https://docs.kernel.org/userspace-api/landlock.html#abstract-unix-socket-abi-6

               This prevents multiple FODs from communicating with each other
               via abstract sockets. Note that cooperating processes outside the
               sandbox can still connect to an abstract socket created by the FOD. To
               mitigate that issue entirely we'd still need network namespaces.

               TODO: Consider adding more landlock rules for filesystem access as
               defense-in-depth on top. */
            return LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET;

        if (abiVersion == -1)
            debug("landlock is not available");
        else
            debug("landlock version %d does not support LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET", abiVersion);
        return 0;
    }();
    return cached;
#else
    return 0;
#endif
}

#if DO_LANDLOCK

/** Apply `landlockScopedMask()` to *this* process. The `enterChroot` path; the launch-spec
 *  path installs the same mask in the helper instead. */
static void setupLandlock()
{
    uint64_t scoped = landlockScopedMask();
    if (!scoped)
        return;

    ::landlock_ruleset_attr attr = {
        .scoped = scoped,
    };

    /* This better not fail - if the kernel reports a new enough ABI version we
       should treat any errors as fatal from now on. */
    AutoCloseFD rulesetFd = landlockCreateRuleset(&attr, sizeof(attr), 0);
    if (!rulesetFd)
        throw SysError("failed to create a landlock ruleset");

    if (landlockRestrictSelf(rulesetFd.get(), 0) == -1)
        throw SysError("failed to apply landlock");

    debug("applied landlock sandboxing");
}

#endif

/**
 * Bind a path into the chroot.
 *
 * The implementation lives in `sandbox-mount.cc`, dependency-free, because
 * `nix-launch-builder` performs these mounts after `exec` and cannot link libstore or
 * libutil to reach it --- measured, linking libnixutil alone costs 1.9 ms per build,
 * more than the page-table copying the launch rewrite exists to remove.
 *
 * This call site exists so there is **one** implementation rather than two. It is the
 * most escape-sensitive function in the sandbox, and a second copy of it is a second
 * chance to get path traversal wrong; routing the ordinary path through the same code
 * also means the existing functional suites cover what the helper runs.
 *
 * Diagnostics are reproduced exactly: `Error::what` is a format taking the path, so the
 * messages and the position of the path within them are unchanged. They are user-facing
 * --- these are `extra-sandbox-paths` rejections --- and the suite greps them.
 */
static void doBind(
    const std::filesystem::path & source,
    Descriptor chrootRootDirFd,
    const std::filesystem::path & target,
    const std::filesystem::path & chrootRootDirPath,
    bool optional = false)
{
    debug("bind mounting %1% to %2%", PathFmt(source), PathFmt(chrootRootDirPath / target));

    auto err = sandboxMount::bindPath(chrootRootDirFd, source.c_str(), target.c_str(), optional);
    if (!err)
        return;

    /* The path a message refers to is the source for some failures and the target for
       others; `bindPath` reports whichever it was working on. Render it the way the
       original did, through PathFmt. */
    auto path = PathFmt(std::filesystem::path{err.path ? err.path : ""});

    if (err.errNo)
        throw SysError(err.errNo, err.what, path);
    else
        throw Error(err.what, path);
}

static const std::filesystem::path procPath = "/proc";

void LinuxDerivationBuilder::enterChroot()
{
    auto & localSettings = store.config->getLocalSettings();

    /* Set the NO_NEW_PRIVS before doing seccomp/landlock setup.
       landlock_restrict_self requires either NO_NEW_PRIVS or CAP_SYS_ADMIN.
       With user namespaces we do get CAP_SYS_ADMIN. */
    if (!localSettings.allowNewPrivileges)
        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == -1)
            throw SysError("failed to set PR_SET_NO_NEW_PRIVS");

    setupSeccomp(localSettings);

#if DO_LANDLOCK
    try {
        setupLandlock();
    } catch (SysError & e) {
        if (e.errNo != EPERM)
            throw;
        /* If allowNewPrivileges is true and we don't have CAP_SYS_ADMIN
           this code path might be hit. */
        warn("setting up landlock: %s", e.message());
    }
#endif

    linux::setPersonality({
        .system = drv.platform,
        .impersonateLinux26 = localSettings.impersonateLinux26,
    });
}

uid_t ChrootLinuxDerivationBuilder::sandboxUid()
{
    return usingUserNamespace ? (!buildUser || buildUser->getUIDCount() == 1 ? 1000 : 0) : buildUser->getUID();
}

gid_t ChrootLinuxDerivationBuilder::sandboxGid()
{
    return usingUserNamespace ? (!buildUser || buildUser->getUIDCount() == 1 ? 100 : 0)
                              : ChrootDerivationBuilder::sandboxGid();
}

std::unique_ptr<UserLock> ChrootLinuxDerivationBuilder::getBuildUser()
{
    return acquireUserLock(settings.nixStateDir, store.config->getLocalSettings(), drv.useUidRange() ? 65536 : 1, true);
}

void ChrootLinuxDerivationBuilder::prepareUser()
{
    if ((buildUser && buildUser->getUIDCount() != 1) || store.config->getLocalSettings().useCgroups) {
        experimentalFeatureSettings.require(Xp::Cgroups);

        /* If we're running from the daemon, then this will return the
           root cgroup of the service. Otherwise, it will return the
           current cgroup. */
        auto cgroupFS = linux::getCgroupFS();
        if (!cgroupFS)
            throw Error("cannot determine the cgroups file system");
        auto rootCgroupPath = *cgroupFS / linux::getRootCgroup().rel();
        if (!pathExists(rootCgroupPath))
            throw Error("expected cgroup directory %s", PathFmt(rootCgroupPath));

        static std::atomic<unsigned int> counter{0};

        cgroup = rootCgroupPath
                 / (buildUser ? fmt("nix-build-uid-%d", buildUser->getUID())
                              : fmt("nix-build-pid-%d-%d", getpid(), counter++));

        debug("using cgroup %s", PathFmt(*cgroup));

        /* When using a build user, record the cgroup we used for that
           user so that if we got interrupted previously, we can kill
           any left-over cgroup first. */
        if (buildUser) {
            auto cgroupsDir = std::filesystem::path{settings.nixStateDir} / "cgroups";
            createDirs(cgroupsDir);

            auto cgroupFile = cgroupsDir / std::to_string(buildUser->getUID());

            if (pathExists(cgroupFile)) {
                auto prevCgroup = readFile(cgroupFile);
                linux::destroyCgroup(prevCgroup);
            }

            writeFile(cgroupFile, cgroup->native());
        }
    }

    // Kill any processes left in the cgroup or build user.
    DerivationBuilderImpl::prepareUser();
}

void ChrootLinuxDerivationBuilder::prepareSandbox()
{
    ChrootDerivationBuilder::prepareSandbox();

    if (cgroup) {
        if (mkdir(cgroup->c_str(), 0755) != 0)
            throw SysError("creating cgroup %s", PathFmt(*cgroup));
        chownToBuilder(*cgroup);
        chownToBuilder(*cgroup / "cgroup.procs");
        chownToBuilder(*cgroup / "cgroup.threads");
        // chownToBuilder(*cgroup / "cgroup.subtree_control");
    }
}

/**
 * How a pre-exec stage reports back when it shares the daemon's address space (7b-2b).
 *
 * This replaces the `sendPid` pipe: under CLONE_VM the shared address space already *is* a
 * channel, so a pid is a store rather than a `fmt` plus a `write` plus a `readLine`. It
 * also replaces `handleChildException`, which cannot run there --- it allocates and writes
 * `std::cerr`, whose stream state the suspended daemon owns.
 *
 * `what` therefore points at a string *literal*, never at formatted text; the daemon
 * rebuilds the `SysError`/`Error` from `{errNo, what}` on the other side. `errNo == 0`
 * means "plain `Error`, no strerror suffix", which some messages the functional suite
 * greps depend on.
 *
 * Ordering is the vfork shape: release fence in the stage, acquire fence in the daemon.
 * The kernel's exec/exit path already provides the barrier, so these compile to nothing
 * on x86 and exist to say which side owns the field when.
 */
struct LaunchHandoff
{
    pid_t innerPid = -1;
    int errNo = 0;
    const char * what = nullptr;
};

void ChrootLinuxDerivationBuilder::startChild()
{
    RunChildArgs args{
#if NIX_WITH_AWS_AUTH
        .awsCredentials = preResolveAwsCredentials(),
#endif
    };

    /* Set up private namespaces for the build:

        - The PID namespace causes the build to start as PID 1.
          Processes outside of the chroot are not visible to those
          on the inside, but processes inside the chroot are
          visible from the outside (though with different PIDs).

        - The private mount namespace ensures that all the bind
          mounts we do will only show up in this process and its
          children, and will disappear automatically when we're
          done.

        - The private network namespace ensures that the builder
          cannot talk to the outside world (or vice versa).  It
          only has a private loopback interface. (Fixed-output
          derivations are not run in a private network namespace
          to allow functions like fetchurl to work.)

        - The IPC namespace prevents the builder from communicating
          with outside processes using SysV IPC mechanisms (shared
          memory, message queues, semaphores).  It also ensures
          that all IPC objects are destroyed when the builder
          exits.

        - The UTS namespace ensures that builders see a hostname of
          localhost rather than the actual hostname.

       We use a helper process to do the clone() to work around
       clone() being broken in multi-threaded programs due to
       at-fork handlers not being run. Note that we use
       CLONE_PARENT to ensure that the real builder is parented to
       us.
    */

    userNamespaceSync.create();

    usingUserNamespace = userNamespacesSupported();

    /* Built before the clone, because it names the sync pipe the child will block on and
       because building it needs the heap. Empty on the lever-off path. */
    AutoCloseFD specFd;
    std::filesystem::path helperPath;
    bool useHelper = getEnv("NIX_PROTO_LIBEXEC_LAUNCH") == "1" && !drv.isBuiltin();
    if (useHelper) {
        specFd = makeLaunchSpec();
        helperPath = launchBuilderPath();
    }

    /* Both launch levers are read HERE rather than in the stage that acts on them:
       `getEnv` allocates, and under `outerSharedVm` neither stage may.

       - `sharedVmLaunch` (7b-1) clones the *inner* stage with CLONE_VM, so it shares the
         outer stage --- itself an ordinary fork of the daemon, single-threaded and about
         to be suspended. That halves the page-table copying, and the "no allocation" rule
         does not bite, because the heap being shared is a copy-on-write copy nobody else
         is using.
       - `outerSharedVm` (7b-2b) makes the *outer* stage a CLONE_VM child too, which
         removes the last full copy of the daemon's address space --- 87% of parent-thread
         CPU at per-edge Chromium scale, ~178k forks per cold build. From here on the
         shared heap is the daemon's *live* heap, with the daemon's other threads still
         running, so both stages must obey signal-handler-grade rules: no allocation, no
         exceptions, no glibc credential wrappers, no `std::cerr`. See
         `startProcessSharedVM`'s contract, and `doExecChild` in libutil for the same
         discipline applied to `vfork`. */
    bool sharedVmLaunch = useHelper && getEnv("NIX_PROTO_VFORK_LAUNCH") == "1";
    bool outerSharedVm = sharedVmLaunch && getEnv("NIX_PROTO_VFORK_OUTER") == "1";

    ProcessOptions options;
    options.cloneFlags = CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS | CLONE_PARENT | SIGCHLD;
    if (derivationType.isSandboxed())
        options.cloneFlags |= CLONE_NEWNET;
    if (usingUserNamespace)
        options.cloneFlags |= CLONE_NEWUSER;

    /* --- Prep the stages are no longer allowed to do for themselves (7b-2b).

       Each item below is an allocation, a lock, or a `std::string` return value that would
       land in the daemon's live heap once the outer stage shares its address space. Done
       unconditionally rather than under `if (outerSharedVm)`: one code path is one thing
       to audit, and the ordinary path exercises exactly what the shared-VM path runs. */

    /* `openSlave()` resolves the name with `getPtsName`, which returns a `std::string`. */
    char ptsName[PATH_MAX];
    {
        auto name = getPtsName(builderOut.get());
        if (name.size() >= sizeof(ptsName))
            throw Error("pseudoterminal slave name '%s' does not fit in PATH_MAX", name);
        memcpy(ptsName, name.c_str(), name.size() + 1);
    }

    /* Reading a `Setting` takes a lock. */
    const bool requireDropGroups = store.config->getLocalSettings().requireDropSupplementaryGroups;

    /* `fmt` allocates; `helperPath.c_str()` does not, so it is used in place. */
    const std::string specFdArg = useHelper ? fmt("%d", specFd.get()) : std::string{};

    /* Where a stage reports its result. Under CLONE_VM the shared address space *is* the
       channel, which is why the `sendPid` pipe and the `fmt("%d\n", child)` that fed it
       are gone from that path --- and it is the only channel available, since formatting a
       message or writing `std::cerr` are both forbidden there. A *forked* stage would
       write a copy-on-write copy the daemon can never see, so that path keeps the pipe. */
    LaunchHandoff handoff;
    Pipe sendPid;
    if (!outerSharedVm)
        sendPid.create();

    /* The inner stage: the clone that runs it has already created the namespaces, so this
       finishes the pre-exec setup and execs the helper. */
    auto innerBody = [&]() -> int {
        auto report = [&](int errNo, const char * what) {
            if (!outerSharedVm) {
                if (errNo)
                    throw SysError(errNo, "%s", what);
                throw Error("%s", what);
            }
            /* `what` is a string LITERAL, always. Formatting allocates, and
               `handleChildException` --- what the forking path uses --- allocates *and*
               writes `std::cerr`, whose stream state the suspended daemon owns. The
               daemon turns {errNo, what} back into the exception this used to throw. */
            handoff.errNo = errNo;
            handoff.what = what;
            std::atomic_thread_fence(std::memory_order_release);
            _exit(1);
        };
        auto die = [&](const char * what) { report(errno, what); };

        if (sharedVmLaunch) {
            /* startProcess's wrapper normally does this; there is no wrapper
               on the shared-VM path. Without it a killed daemon leaves
               runaway builders. */
            if (prctl(PR_SET_PDEATHSIG, SIGKILL) == -1)
                die("setting death signal");
        }
        /* commonChildInit minus the logger (7b-2a): `logger =
           makeSimpleLogger().release()` is a heap allocation and a
           write to a global, both of which are daemon-clobbering
           hazards now that 7b-2b makes this body share the daemon's
           address space. The launch path reports through raw fds
           and never logs, so it never needed one. */
        if (auto what = restoreProcessContextNoThrow())
            die(what);
        if (setsid() == -1)
            die("creating a new session");
        if (dup2(STDERR_FILENO, STDOUT_FILENO) == -1)
            die("cannot dup stderr into stdout");
        {
            int fdDevNull = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (fdDevNull == -1)
                die("cannot open '/dev/null'");
            if (dup2(fdDevNull, STDIN_FILENO) == -1)
                die("cannot dup null device into stdin");
            close(fdDevNull);
        }

        /* Seccomp, NO_NEW_PRIVS, personality and landlock used to be applied HERE,
           surviving the execve (7a's design; the helper links libc alone and cannot run
           libseccomp). 7b-2a activated the escape hatch that comment described --- the
           daemon pre-compiles the BPF and the helper installs it with a bare prctl,
           restoring the classic post-pivot ordering --- and 7b-2b did the same for
           landlock, which had to move for the same reason: `landlock_create_ruleset`
           allocates, and this body now shares the daemon's heap. Nothing sandbox-defining
           is applied here any more; see `addLaunchSpecFields`. */

        /* Both fds must survive the exec: the spec to be mapped, and the
           sync pipe so the helper can block until the parent has written
           our uid map and captured our mount namespace. */
        if (fcntl(specFd.get(), F_SETFD, 0) == -1)
            die("clearing close-on-exec on the launch spec");
        if (fcntl(userNamespaceSync.readSide.get(), F_SETFD, 0) == -1)
            die("clearing close-on-exec on the sandbox sync pipe");

        /* Last, because it drops this process's effective set. */
        if (auto what = raiseAmbientCaps())
            die(what);

        execl(helperPath.c_str(), "nix-launch-builder", specFdArg.c_str(), nullptr);

        /* The path is not in the message any more: it would have to be formatted. It is a
           fixed libexec path, and the daemon logs it on the way in. */
        die("executing the sandbox setup helper");

        /* Unreachable --- `die` either throws or `_exit`s --- but `die` is a lambda, so the
           compiler cannot see that. Exiting non-zero is the right fallback anyway: the
           daemon reports "unable to start build process". */
        return 1;
    };

    /* Wrapped once, in the daemon, because `fun<int()>` holds a `std::function` and
       building one allocates --- so the outer stage cannot build it. The wrapper is the
       only thing that differs between the paths: a forking stage reports exceptions on
       stderr, a shared-VM stage has nothing left that throws and no stream it may
       touch. */
    const fun<int()> innerMain = [&]() -> int {
        if (outerSharedVm)
            return innerBody();
        /* No wrapper on the CLONE_VM path, so exceptions have to be caught before they
           reach the clone entry point and terminate. This reproduces what startProcess's
           wrapper does: report the exception on stderr, where the parent reads it. */
        try {
            return innerBody();
        } catch (...) {
            handleChildException(true);
        }
        _exit(1);
    };

    /* The outer stage exists to hold the mutations that must not touch the daemon --- the
       pty slave becoming stderr, and dropping supplementary groups, which has to happen
       before CLONE_NEWUSER --- and then to clone the inner stage with CLONE_PARENT so the
       builder is parented to the daemon rather than to a process that is about to exit. */
    const fun<int()> outerMain = [&]() -> int {
        auto report = [&](int errNo, const char * what) {
            if (!outerSharedVm) {
                if (errNo)
                    throw SysError(errNo, "%s", what);
                throw Error("%s", what);
            }
            handoff.errNo = errNo;
            handoff.what = what;
            std::atomic_thread_fence(std::memory_order_release);
            _exit(1);
        };
        auto die = [&](const char * what) { report(errno, what); };

        if (!outerSharedVm)
            sendPid.readSide.close();

        /* We need to open the slave early, before CLONE_NEWUSER. Otherwise we get EPERM
           when running as root. */
        if (auto what = openSlaveNoThrow(ptsName))
            die(what);

        /* Drop additional groups here because we can't do it after we've created the new
           user namespace.

           A raw syscall, not glibc's `setgroups`: glibc implements the POSIX
           "credentials are per-process" rule by signalling every thread to make the
           same change (`nptl(7)`, `__nptl_setxid`), and under CLONE_VM that machinery
           walks the *daemon's* thread list and waits on the daemon's threads. The
           SYS_setgroups32 dance is glibc defining SYS_setgroups as the 16-bit call;
           see `doExecChild` in libutil, which has the same problem. */
#ifdef SYS_setgroups32
        long setgroupsCall = SYS_setgroups32;
#else
        long setgroupsCall = SYS_setgroups;
#endif
        if (::syscall(setgroupsCall, 0, nullptr) == -1) {
            if (errno != EPERM)
                die("setgroups failed");
            if (requireDropGroups)
                report(
                    0, "setgroups failed. Set the require-drop-supplementary-groups option to false to skip this step.");
        }

        pid_t child;

        if (useHelper) {
            if (sharedVmLaunch) {
                /* CLONE_VM skips the page-table copy that makes process creation scale
                   with the daemon's heap; CLONE_VFORK is what makes it safe, by
                   suspending us until the child execs, so the clone stack is provably
                   unused by the time this returns. The out-param spelling is the
                   no-throw one --- under `outerSharedVm` an exception here would
                   allocate in the daemon's heap and unwind with no handler. */
                SharedVMError err;
                child = startProcessSharedVM(innerMain, options.cloneFlags | CLONE_VM | CLONE_VFORK, &err);
                if (child == -1) {
                    errno = err.errNo;
                    die(err.what);
                }
            } else
                child = startProcess([&]() { innerMain(); }, options);
        } else
            child = startProcess([this, args = std::move(args)]() { runChild(std::move(args)); }, options);

        if (outerSharedVm) {
            /* The inner stage writes the same struct, so a failure it reported before
               exec must not be overwritten with a pid the daemon would then wait on. */
            std::atomic_thread_fence(std::memory_order_acquire);
            if (handoff.what)
                _exit(1);
            handoff.innerPid = child;
            std::atomic_thread_fence(std::memory_order_release);
        } else
            writeFull(sendPid.writeSide.get(), fmt("%d\n", child));

        _exit(0);
    };

    Pid helper;
    if (outerSharedVm) {
        SharedVMError err;
        pid_t outerPid = startProcessSharedVM(outerMain, CLONE_VM | CLONE_VFORK, &err);
        if (outerPid == -1)
            throw SysError(err.errNo, "%s", err.what);
        helper = outerPid;
    } else
        helper = startProcess([&]() {
            try {
                outerMain();
            } catch (...) {
                handleChildException(true);
                _exit(1);
            }
        });

    if (!outerSharedVm)
        sendPid.writeSide.close();

    if (auto status = helper.wait(); !statusOk(status)) {
        /* The shared-VM stages report {errno, literal} through the handoff instead of
           formatting onto stderr, so turn that back into the exception the forking path
           would have thrown. */
        std::atomic_thread_fence(std::memory_order_acquire);
        if (outerSharedVm && handoff.what) {
            if (handoff.errNo)
                throw SysError(handoff.errNo, "%s", handoff.what);
            throw Error("%s", handoff.what);
        }
        processSandboxSetupMessages();
        // Only reached if the child process didn't send an exception.
        throw Error("unable to start build process: %s", statusToString(status));
    }

    userNamespaceSync.readSide = -1;

    /* Make sure that we write *something* to the child in case of
       an exception. Note that merely closing
       `userNamespaceSync.writeSide` doesn't work in
       multi-threaded Nix, since several child processes may have
       inherited `writeSide` (and O_CLOEXEC doesn't help because
       the children may not do an execve). */
    bool userNamespaceSyncDone = false;
    Finally cleanup([&]() {
        try {
            if (!userNamespaceSyncDone)
                writeFull(userNamespaceSync.writeSide.get(), "0\n");
        } catch (...) {
        }
        userNamespaceSync.writeSide = -1;
    });

    if (outerSharedVm) {
        std::atomic_thread_fence(std::memory_order_acquire);
        assert(handoff.innerPid > 0);
        pid = handoff.innerPid;
    } else {
        FdSource sendPidSource(sendPid.readSide.get());
        auto ss = tokenizeString<std::vector<std::string>>(sendPidSource.readLine());
        assert(ss.size() == 1);
        pid = string2Int<pid_t>(ss[0]).value();
    }
    auto thisProcPath = procPath / std::to_string(static_cast<pid_t>(pid));

    if (usingUserNamespace) {
        /* Set the UID/GID mapping of the builder's user namespace
           such that the sandbox user maps to the build user, or to
           the calling user (if build users are disabled). */
        uid_t hostUid = buildUser ? buildUser->getUID() : getuid();
        uid_t hostGid = buildUser ? buildUser->getGID() : getgid();
        uid_t nrIds = buildUser ? buildUser->getUIDCount() : 1;

        writeFile(thisProcPath / "uid_map", fmt("%d %d %d", sandboxUid(), hostUid, nrIds));

        if (!buildUser || buildUser->getUIDCount() == 1)
            writeFile(thisProcPath / "setgroups", "deny");

        writeFile(thisProcPath / "gid_map", fmt("%d %d %d", sandboxGid(), hostGid, nrIds));
    } else {
        debug("note: not using a user namespace");
        if (!buildUser)
            throw Error(
                "cannot perform a sandboxed build because user namespaces are not enabled; check /proc/sys/user/max_user_namespaces");
    }

    /* Now that we know the sandbox uid/gid, we can write
       /etc/passwd and /etc/group. */
    writeFile(
        chrootRootDir / "etc" / "passwd",
        fmt("root:x:0:0:Nix build user:%3%:/noshell\n"
            "nixbld:x:%1%:%2%:Nix build user:%3%:/noshell\n"
            "nobody:x:65534:65534:Nobody:/:/noshell\n",
            sandboxUid(),
            sandboxGid(),
            store.config->getLocalSettings().sandboxBuildDir.get().native()));

    writeFile(
        chrootRootDir / "etc" / "group",
        fmt("root:x:0:\n"
            "nixbld:!:%1%:\n"
            "nogroup:x:65534:\n",
            sandboxGid()));

    /* Save the mount- and user namespace of the child. We have to do this
     * *before* the child does a chroot. */
    auto sandboxPath = thisProcPath / "ns";
    sandboxMountNamespace = open((sandboxPath / "mnt").c_str(), O_RDONLY | O_CLOEXEC);
    if (sandboxMountNamespace.get() == -1)
        throw SysError("getting sandbox mount namespace");

    if (usingUserNamespace) {
        sandboxUserNamespace = open((sandboxPath / "user").c_str(), O_RDONLY | O_CLOEXEC);
        if (sandboxUserNamespace.get() == -1)
            throw SysError("getting sandbox user namespace");
    }

    /* Move the child into its own cgroup. */
    if (cgroup)
        writeFile(*cgroup / "cgroup.procs", fmt("%d", (pid_t) pid));

    /* Signal the builder that we've updated its user namespace. */
    writeFull(userNamespaceSync.writeSide.get(), "1\n");
    userNamespaceSyncDone = true;
}

void ChrootLinuxDerivationBuilder::enterChroot()
{
    userNamespaceSync.writeSide = -1;

    if (readLine(userNamespaceSync.readSide.get()) != "1")
        throw Error("user namespace initialisation failed");

    userNamespaceSync.readSide = -1;

    if (derivationType.isSandboxed()) {

        /* Initialise the loopback interface. */
        AutoCloseFD fd(socket(PF_INET, SOCK_DGRAM, IPPROTO_IP));
        if (!fd)
            throw SysError("cannot open IP socket");

        using namespace std::string_view_literals;
        struct ifreq ifr = {};
        std::ranges::copy("lo"sv, ifr.ifr_name);
        ifr.ifr_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
        if (ioctl(fd.get(), SIOCSIFFLAGS, &ifr) == -1)
            throw SysError("cannot set loopback interface flags");
    }

    /* Set the hostname etc. to fixed values. */
    char hostname[] = "localhost";
    if (sethostname(hostname, sizeof(hostname)) == -1)
        throw SysError("cannot set host name");
    char domainname[] = "(none)"; // kernel default
    if (setdomainname(domainname, sizeof(domainname)) == -1)
        throw SysError("cannot set domain name");

    /* Make all filesystems private.  This is necessary
       because subtrees may have been mounted as "shared"
       (MS_SHARED).  (Systemd does this, for instance.)  Even
       though we have a private mount namespace, mounting
       filesystems on top of a shared subtree still propagates
       outside of the namespace.  Making a subtree private is
       local to the namespace, though, so setting MS_PRIVATE
       does not affect the outside world. */
    if (mount(0, "/", 0, MS_PRIVATE | MS_REC, 0) == -1)
        throw SysError("unable to make '/' private");

    /* Bind-mount chroot directory to itself, to treat it as a
       different filesystem from /, as needed for pivot_root. */
    if (mount(chrootRootDir.c_str(), chrootRootDir.c_str(), 0, MS_BIND, 0) == -1)
        throw SysError("unable to bind mount %1%", PathFmt(chrootRootDir));

    /* Bind-mount the sandbox's Nix store onto itself so that
       we can mark it as a "shared" subtree, allowing bind
       mounts made in *this* mount namespace to be propagated
       into the child namespace created by the
       unshare(CLONE_NEWNS) call below.

       Marking chrootRootDir as MS_SHARED causes pivot_root()
       to fail with EINVAL. Don't know why. */
    std::filesystem::path chrootStoreDir = chrootRootDir / std::filesystem::path(store.storeDir).relative_path();

    if (mount(chrootStoreDir.c_str(), chrootStoreDir.c_str(), 0, MS_BIND, 0) == -1)
        throw SysError("unable to bind mount the Nix store at %1%", PathFmt(chrootStoreDir));

    if (mount(0, chrootStoreDir.c_str(), 0, MS_SHARED, 0) == -1)
        throw SysError("unable to make %s shared", PathFmt(chrootStoreDir));

    /* Set up a nearly empty /dev, unless the user asked to
       bind-mount the host /dev. */
    Strings ss;
    if (pathsInChroot.find("/dev") == pathsInChroot.end()) {
        createDirs(chrootRootDir / "dev" / "shm");
        createDirs(chrootRootDir / "dev" / "pts");
        ss.push_back("/dev/full");
        if (systemFeatures.count("kvm")) {
            if (pathExists("/dev/kvm")) {
                ss.push_back("/dev/kvm");
            } else {
                warn(
                    "KVM is enabled in system-features but /dev/kvm is not available. "
                    "QEMU builds may fall back to slow emulation. "
                    "Consider removing 'kvm' from system-features in nix.conf if KVM is not supported on this system.");
            }
        }
        ss.push_back("/dev/null");
        ss.push_back("/dev/random");
        ss.push_back("/dev/tty");
        ss.push_back("/dev/urandom");
        ss.push_back("/dev/zero");
        createSymlink("/proc/self/fd", chrootRootDir / "dev" / "fd");
        createSymlink("/proc/self/fd/0", chrootRootDir / "dev" / "stdin");
        createSymlink("/proc/self/fd/1", chrootRootDir / "dev" / "stdout");
        createSymlink("/proc/self/fd/2", chrootRootDir / "dev" / "stderr");
    }

    /* Fixed-output derivations typically need to access the
       network, so give them access to /etc/resolv.conf and so
       on. */
    if (!derivationType.isSandboxed()) {
        // Only use nss functions to resolve hosts and
        // services. Don’t use it for anything else that may
        // be configured for this system. This limits the
        // potential impurities introduced in fixed-outputs.
        writeFile(chrootRootDir / "etc" / "nsswitch.conf", "hosts: files dns\nservices: files\n");

        /* N.B. it is realistic that these paths might not exist. It
           happens when testing Nix building fixed-output derivations
           within a pure derivation. */
        for (auto & path : {"/etc/resolv.conf", "/etc/services", "/etc/hosts"})
            if (pathExists(path))
                ss.push_back(path);

        if (auto & caFile = fileTransferSettings.caFile.get()) {
            if (pathExists(*caFile))
                pathsInChroot.try_emplace(
                    "/etc/ssl/certs/ca-certificates.crt", canonPath(caFile->native(), true), true);
        }
    }

    for (auto & i : ss) {
        // For backwards-compatibility, resolve all the symlinks in the
        // chroot paths.
        auto canonicalPath = canonPath(i, true);
        pathsInChroot.emplace(i, canonicalPath);
    }

    /* We really do have to reopen the dirfd in the child, otherwise move_mount dies with EINVAL. */
    AutoCloseFD chrootRootDirFd = openDirectory(chrootRootDir, FinalSymlink::DontFollow);
    if (!chrootRootDirFd)
        throw SysError("opening directory %s", PathFmt(chrootRootDir));

    /* Bind-mount all the directories from the "host"
       filesystem that we want in the chroot
       environment. */
    for (auto & i : pathsInChroot) {
        if (i.second.source == "/proc")
            continue; // backwards compatibility
#if HAVE_EMBEDDED_SANDBOX_SHELL
        if (i.second.source == "__embedded_sandbox_shell__") {
            static constexpr unsigned char sh[] = {
#  embed EMBEDDED_SANDBOX_SHELL_PATH
            };
            auto dst = chrootRootDir / i.first.relative_path();
            createDirs(dst.parent_path());
            writeFile(dst, std::string_view((const char *) sh, sizeof(sh)));
            chmod(dst, 0555);
        } else
#endif
        {
            doBind(i.second.source, chrootRootDirFd.get(), i.first.relative_path(), chrootRootDir, i.second.optional);
        }
    }

    /* Bind a new instance of procfs on /proc. */
    createDirs(chrootRootDir / "proc");
    if (mount("none", (chrootRootDir / "proc").c_str(), "proc", 0, 0) == -1)
        throw SysError("mounting /proc");

    /* Mount sysfs on /sys. */
    if (buildUser && buildUser->getUIDCount() != 1) {
        createDirs(chrootRootDir / "sys");
        if (mount("none", (chrootRootDir / "sys").c_str(), "sysfs", 0, 0) == -1)
            throw SysError("mounting /sys");
    }

    /* Mount a new tmpfs on /dev/shm to ensure that whatever
       the builder puts in /dev/shm is cleaned up automatically. */
    if (pathExists("/dev/shm")
        && mount(
               "none",
               (chrootRootDir / "dev" / "shm").c_str(),
               "tmpfs",
               0,
               fmt("size=%s", store.config->getLocalSettings().sandboxShmSize).c_str())
               == -1)
        throw SysError("mounting /dev/shm");

    /* Mount a new devpts on /dev/pts.  Note that this
       requires the kernel to be compiled with
       CONFIG_DEVPTS_MULTIPLE_INSTANCES=y (which is the case
       if /dev/ptx/ptmx exists). */
    if (pathExists("/dev/pts/ptmx") && !pathExists(chrootRootDir / "dev" / "ptmx")
        && !pathsInChroot.count("/dev/pts")) {
        if (mount("none", (chrootRootDir / "dev" / "pts").c_str(), "devpts", 0, "newinstance,mode=0620") == 0) {
            createSymlink("/dev/pts/ptmx", chrootRootDir / "dev" / "ptmx");

            /* Make sure /dev/pts/ptmx is world-writable.  With some
                Linux versions, it is created with permissions 0.  */
            chmod(chrootRootDir / "dev" / "pts" / "ptmx", 0666);
        } else {
            if (errno != EINVAL)
                throw SysError("mounting /dev/pts");
            doBind("/dev/pts", chrootRootDirFd.get(), "dev/pts", chrootRootDir);
            doBind("/dev/ptmx", chrootRootDirFd.get(), "dev/ptmx", chrootRootDir);
        }
    }

    /* Make /etc unwritable */
    if (!drv.useUidRange())
        chmod(chrootRootDir / "etc", 0555);

    /* Unshare this mount namespace. This is necessary because
       pivot_root() below changes the root of the mount
       namespace. This means that the call to setns() in
       addDependency() would hide the host's filesystem,
       making it impossible to bind-mount paths from the host
       Nix store into the sandbox. Therefore, we save the
       pre-pivot_root namespace in
       sandboxMountNamespace. Since we made /nix/store a
       shared subtree above, this allows addDependency() to
       make paths appear in the sandbox. */
    if (unshare(CLONE_NEWNS) == -1)
        throw SysError("unsharing mount namespace");

    /* Unshare the cgroup namespace. This means
       /proc/self/cgroup will show the child's cgroup as '/'
       rather than whatever it is in the parent. */
    if (cgroup && unshare(CLONE_NEWCGROUP) == -1)
        throw SysError("unsharing cgroup namespace");

    /* Do the chroot(). */
    if (chdir(chrootRootDir.c_str()) == -1)
        throw SysError("cannot change directory to %1%", PathFmt(chrootRootDir));

    if (mkdir("real-root", 0500) == -1)
        throw SysError("cannot create real-root directory");

    if (pivot_root(".", "real-root") == -1)
        throw SysError("cannot pivot old root directory onto %1%", PathFmt(chrootRootDir / "real-root"));

    if (chroot(".") == -1)
        throw SysError("cannot change root directory to %1%", PathFmt(chrootRootDir));

    if (umount2("real-root", MNT_DETACH) == -1)
        throw SysError("cannot unmount real root filesystem");

    if (rmdir("real-root") == -1)
        throw SysError("cannot remove real-root directory");

    LinuxDerivationBuilder::enterChroot();
}

/**
 * Make every capability survive the `execve` into `nix-launch-builder`.
 *
 * The helper is exec'd before the parent has written our `uid_map`, so our euid inside
 * the new user namespace is the overflow uid --- not root. For a file with no file
 * capabilities the kernel then computes `P'(permitted) = P(ambient)` on exec, so without
 * this the helper starts with nothing and its first `mount` fails with EPERM. Raising the
 * ambient set is what carries `CAP_SYS_ADMIN` across.
 *
 * Adapted from Lix (`lix/libstore/platform/linux.cc:205-241`, LGPL-2.1-or-later),
 * including its reason for going around libcap --- a large build closure for a handful of
 * bits --- and its `EINVAL` swallow, which covers kernels older than the capability
 * numbers these headers know about.
 *
 * @return nullptr on success, or a string literal naming what failed with `errno` still
 * set. It reports rather than throws because its only caller runs in a stage that shares
 * the daemon's address space, where throwing allocates (7b-2b).
 */
static const char * raiseAmbientCaps()
{
    static constexpr uint32_t LINUX_CAPABILITY_VERSION_3 = 0x20080522;
    static constexpr uint32_t LINUX_CAPABILITY_U32S_3 = 2;

    struct
    {
        uint32_t version;
        int pid;
    } header = {LINUX_CAPABILITY_VERSION_3, 0};

    struct
    {
        uint32_t effective, permitted, inheritable;
    } data[LINUX_CAPABILITY_U32S_3] = {};

    /* Ambient capabilities may only be raised for capabilities that are already both
       permitted and inheritable. Effective is left alone: this process has already done
       everything it needs caps for, and only the exec'd helper requires them. */
    for (unsigned cap = 0; cap <= CAP_LAST_CAP; ++cap) {
        assert(cap / 32 < LINUX_CAPABILITY_U32S_3);
        data[cap / 32].permitted |= 1u << (cap % 32);
        data[cap / 32].inheritable |= 1u << (cap % 32);
    }

    if (syscall(SYS_capset, &header, data) == -1)
        return "setting capabilities for the sandbox setup helper";

    for (unsigned cap = 0; cap <= CAP_LAST_CAP; ++cap)
        if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap, 0, 0) == -1 && errno != EINVAL)
            return "raising ambient capabilities for the sandbox setup helper";

    return nullptr;
}

void ChrootLinuxDerivationBuilder::addLaunchSpecFields(launchSpec::Writer & spec)
{
    using namespace launchSpec;

    /* Correct the credentials the base class wrote. Inside the sandbox we drop to the
       *sandbox* uid, which the user namespace maps back to the build user --- not to the
       build user's own host uid --- and `setUser` sets no supplementary groups here,
       because they were already dropped before the namespace was created. */
    spec.setU64(Field::Uid, sandboxUid());
    spec.setU64(Field::Gid, sandboxGid());
    /* And do NOT call setgroups: the parent writes "deny" to the namespace's setgroups
       file, which makes the call EPERM, and the groups were dropped before the namespace
       existed anyway. ChrootLinuxDerivationBuilder::setUser does not call it either. */
    spec.setU64(Field::SetSupplementaryGids, 0);

    /* This mirrors the first half of enterChroot(). Everything here is either pure
       computation or a write to a host directory the parent already owns and already
       populates (it writes /etc/passwd and /etc/group there a few lines earlier), so it
       does not need the child's namespaces.

       What deliberately does NOT move is anything whose *result* the builder can observe
       through ownership: the directories and symlinks below are created by the helper,
       inside the user namespace, so they end up owned by the build user exactly as they
       are today. Creating them here would leave them owned by the daemon, which reads as
       `nobody` inside the sandbox. */

    auto paths = pathsInChroot;
    Strings deviceNodes;

    if (paths.find("/dev") == paths.end()) {
        deviceNodes.push_back("/dev/full");
        if (systemFeatures.count("kvm") && pathExists("/dev/kvm"))
            deviceNodes.push_back("/dev/kvm");
        deviceNodes.push_back("/dev/null");
        deviceNodes.push_back("/dev/random");
        deviceNodes.push_back("/dev/tty");
        deviceNodes.push_back("/dev/urandom");
        deviceNodes.push_back("/dev/zero");

        spec.setStringList(Field::CreateDirs, Strings{"dev/shm", "dev/pts", "proc"});
        spec.setStringList(Field::SymlinkPaths, Strings{"dev/fd", "dev/stdin", "dev/stdout", "dev/stderr"});
        spec.setStringList(
            Field::SymlinkTargets,
            Strings{"/proc/self/fd", "/proc/self/fd/0", "/proc/self/fd/1", "/proc/self/fd/2"});
    } else
        spec.setStringList(Field::CreateDirs, Strings{"proc"});

    if (!derivationType.isSandboxed()) {
        /* Only use nss functions to resolve hosts and services, to limit the impurities
           a fixed-output derivation can pick up. */
        writeFile(chrootRootDir / "etc" / "nsswitch.conf", "hosts: files dns\nservices: files\n");

        /* These realistically might not exist, e.g. when testing fixed-output
           derivations from inside a pure one. */
        for (auto & path : {"/etc/resolv.conf", "/etc/services", "/etc/hosts"})
            if (pathExists(path))
                deviceNodes.push_back(path);

        if (auto & caFile = fileTransferSettings.caFile.get())
            if (pathExists(*caFile))
                paths.try_emplace("/etc/ssl/certs/ca-certificates.crt", canonPath(caFile->native(), true), true);
    }

    for (auto & i : deviceNodes)
        paths.emplace(i, canonPath(i, true)); // resolve symlinks, for backwards compatibility

    Strings sources, targets;
    std::vector<uint64_t> optional;

    for (auto & i : paths) {
        if (i.second.source == "/proc")
            continue; // backwards compatibility
#if HAVE_EMBEDDED_SANDBOX_SHELL
        if (i.second.source == "__embedded_sandbox_shell__") {
            /* A file the parent materialises rather than a mount, so it never reaches
               the helper's mount list. */
            static constexpr unsigned char sh[] = {
#  embed EMBEDDED_SANDBOX_SHELL_PATH
            };
            auto dst = chrootRootDir / i.first.relative_path();
            createDirs(dst.parent_path());
            writeFile(dst, std::string_view((const char *) sh, sizeof(sh)));
            chmod(dst, 0555);
            continue;
        }
#endif
        sources.push_back(i.second.source.native());
        targets.push_back(i.first.relative_path().native());
        optional.push_back(i.second.optional ? 1 : 0);
    }

    spec.setStringList(Field::MountSources, sources);
    spec.setStringList(Field::MountTargets, targets);
    spec.setU64List(Field::MountOptional, optional);

    spec.setString(Field::ChrootRootDir, chrootRootDir.native());
    spec.setString(
        Field::ChrootStoreDir, (chrootRootDir / std::filesystem::path(store.storeDir).relative_path()).native());

    spec.setU64(Field::PrivateNetwork, derivationType.isSandboxed() ? 1 : 0);
    spec.setString(Field::SandboxShmSize, localSettings.sandboxShmSize.get());
    spec.setU64(Field::MountSysfs, buildUser && buildUser->getUIDCount() != 1 ? 1 : 0);
    spec.setU64(
        Field::MountDevPts,
        pathExists("/dev/pts/ptmx") && !pathExists(chrootRootDir / "dev" / "ptmx") && !paths.count("/dev/pts") ? 1 : 0);
    spec.setU64(Field::UnshareCgroup, cgroup ? 1 : 0);
    spec.setU64(Field::SyncReadFd, userNamespaceSync.readSide.get());
    spec.setU64(Field::MakeEtcReadOnly, drv.useUidRange() ? 0 : 1);

    /* 7b-2a/7b-2b: seccomp, NO_NEW_PRIVS, personality and landlock used to be
       applied by the pre-exec child (surviving the execve); they now cross via
       the spec so the child body can stop running libstore code before 7b-2b
       shares the daemon's heap. The DECISIONS stay daemon-side — they need
       NIX_LOCAL_SYSTEM, utsname, libseccomp and the landlock ABI probe — the
       helper only issues raw prctl/personality/landlock calls. */
    {
        uint64_t pers = 1 << 2; /* ADDR_NO_RANDOMIZE: unconditional, as in setPersonality */
        struct utsname utsbuf;
        uname(&utsbuf);
        constexpr std::string_view localSystem = NIX_LOCAL_SYSTEM;
        if ((drv.platform == "i686-linux"
             && (localSystem == "x86_64-linux"
                 || (!strcmp(utsbuf.sysname, "Linux") && !strcmp(utsbuf.machine, "x86_64"))))
            || drv.platform == "armv7l-linux" || drv.platform == "armv6l-linux" || drv.platform == "armv5tel-linux")
            pers |= 1 << 0; /* PER_LINUX32 */
        if ((drv.platform == "i686-linux" || drv.platform == "x86_64-linux") && localSettings.impersonateLinux26)
            pers |= 1 << 1; /* UNAME26 */
        spec.setU64(Field::PersonalityFlags, pers);

        spec.setU64(Field::NoNewPrivs, localSettings.allowNewPrivileges ? 0 : 1);

        auto bpf = exportSeccompBpf(localSettings);
        if (!bpf.empty())
            spec.setString(Field::SeccompBpf, bpf);

        if (auto scoped = landlockScopedMask())
            spec.setU64(Field::LandlockScoped, scoped);
    }
}

void ChrootLinuxDerivationBuilder::setUser()
{
    preserveDeathSignal([this]() {
        /* Switch to the sandbox uid/gid in the user namespace,
           which corresponds to the build user or calling user in
           the parent namespace. */
        if (setgid(sandboxGid()) == -1)
            throw SysError("setgid failed");
        if (setuid(sandboxUid()) == -1)
            throw SysError("setuid failed");
    });
}

SingleDrvOutputs ChrootLinuxDerivationBuilder::unprepareBuild()
{
    sandboxMountNamespace = -1;
    sandboxUserNamespace = -1;

    return DerivationBuilderImpl::unprepareBuild();
}

void ChrootLinuxDerivationBuilder::killSandbox(bool getStats)
{
    if (cgroup) {
        auto stats = linux::destroyCgroup(*cgroup);
        if (getStats) {
            buildResult.cpuUser = stats.cpuUser;
            buildResult.cpuSystem = stats.cpuSystem;
        }
        return;
    }

    DerivationBuilderImpl::killSandbox(getStats);
}

void ChrootLinuxDerivationBuilder::addDependencyImpl(const StorePath & path)
{
    auto [source, targetRelPath] = ChrootDerivationBuilder::addDependencyPrep(path);
    assert(targetRelPath.is_relative()); /* The path is relative to the chroot. */

    /* Bind-mount the path into the sandbox. This requires
       entering its mount namespace, which is not possible
       in multithreaded programs. So we do this in a
       child process.*/
    Pid child(startProcess([&]() {
        if (usingUserNamespace && (setns(sandboxUserNamespace.get(), CLONE_NEWUSER) == -1))
            throw SysError("entering sandbox user namespace");

        if (setns(sandboxMountNamespace.get(), CLONE_NEWNS) == -1)
            throw SysError("entering sandbox mount namespace");

        /* We really do have to reopen the dirfd in the child, otherwise move_mount dies with EINVAL. */
        AutoCloseFD chrootRootDirFd = openDirectory(chrootRootDir, FinalSymlink::DontFollow);
        if (!chrootRootDirFd)
            throw SysError("opening directory %s", PathFmt(chrootRootDir));
        doBind(source, chrootRootDirFd.get(), targetRelPath, chrootRootDir);

        _exit(0);
    }));

    int status = child.wait();
    if (!statusOk(status))
        throw Error("could not add path '%s' to sandbox: %s", store.printStorePath(path), statusToString(status));
}

} // namespace nix
