#include "nix/store/build/sandbox-mount.hh"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <limits.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Raw syscalls rather than the glibc wrappers, which are recent and which musl lacks
   entirely. libstore polyfills these behind HAVE_OPEN_TREE/HAVE_MOVE_MOUNT from its
   private config; this file has no config to consult, and going straight to the syscall
   is correct everywhere the wrappers would be. */
#ifndef OPEN_TREE_CLONE
#  define OPEN_TREE_CLONE 1
#endif
#ifndef OPEN_TREE_CLOEXEC
#  define OPEN_TREE_CLOEXEC O_CLOEXEC
#endif
#ifndef MOVE_MOUNT_F_EMPTY_PATH
#  define MOVE_MOUNT_F_EMPTY_PATH 0x00000004
#endif
#ifndef MOVE_MOUNT_T_EMPTY_PATH
#  define MOVE_MOUNT_T_EMPTY_PATH 0x00000040
#endif

namespace nix::sandboxMount {

namespace {

int openTree(int dirFd, const char * path, unsigned int flags)
{
    return static_cast<int>(::syscall(__NR_open_tree, dirFd, path, flags));
}

int moveMount(int sourceDirFd, const char * source, int destDirFd, const char * dest, unsigned int flags)
{
    return static_cast<int>(::syscall(__NR_move_mount, sourceDirFd, source, destDirFd, dest, flags));
}

Error fail(const char * what, const char * path)
{
    return Error{what, errno, path};
}

/**
 * Whether `open_tree` is unavailable on this kernel. Latched after the first `ENOSYS` so
 * that a kernel without it does not pay a failing syscall per bind mount --- there can be
 * thousands per build.
 */
bool openTreeUnsupported = false;

/**
 * `mount --bind` by descriptor.
 *
 * `open_tree`+`move_mount` is preferred because it never names a path, so nothing can be
 * swapped underneath it between resolution and use. The fallback does name paths, but
 * only `/proc/self/fd/N` ones that resolve to descriptors already held open, which
 * preserves that property.
 */
Error bindByFd(int sourceFd, int destFd, const char * path)
{
    if (!openTreeUnsupported) {
        int treeFd = openTree(sourceFd, "", OPEN_TREE_CLONE | AT_RECURSIVE | OPEN_TREE_CLOEXEC | AT_EMPTY_PATH);

        if (treeFd >= 0) {
            int rc = moveMount(treeFd, "", destFd, "", MOVE_MOUNT_T_EMPTY_PATH | MOVE_MOUNT_F_EMPTY_PATH);
            int saved = errno;
            ::close(treeFd);
            if (rc == -1) {
                errno = saved;
                return fail("moving bind mount into the sandbox", path);
            }
            return {};
        }

        if (errno != ENOSYS)
            return fail("opening bind mount source", path);

        openTreeUnsupported = true;
    }

    char sourceProc[64], destProc[64];
    ::snprintf(sourceProc, sizeof(sourceProc), "/proc/self/fd/%d", sourceFd);
    ::snprintf(destProc, sizeof(destProc), "/proc/self/fd/%d", destFd);

    if (::mount(sourceProc, destProc, "", MS_BIND | MS_REC, nullptr) == -1)
        return fail("bind mounting into the sandbox", path);

    return {};
}

struct Walk
{
    Error error;
    int fd = -1;    ///< owned by the caller on success, -1 if the walk stayed at the root
    bool isRoot = true;
};

/**
 * Create and open `path`'s directories one component at a time, relative to `rootFd`.
 *
 * Every component is opened `O_NOFOLLOW`, so a symlink planted anywhere along the way
 * fails the walk instead of redirecting it. `..` is tracked rather than resolved: a
 * target may not climb above the root it is relative to, no matter how it is spelled.
 */
Walk createDirsAndOpen(int rootFd, const char * path, size_t len)
{
    Walk walk;
    int parentFd = rootFd;
    int ownedFd = -1;
    unsigned nested = 0;

    size_t i = 0;
    while (i < len) {
        while (i < len && path[i] == '/')
            ++i;

        size_t begin = i;
        while (i < len && path[i] != '/')
            ++i;
        size_t componentLen = i - begin;

        if (componentLen == 0)
            continue;
        if (componentLen == 1 && path[begin] == '.')
            continue;

        if (componentLen == 2 && path[begin] == '.' && path[begin + 1] == '.') {
            if (nested == 0) {
                if (ownedFd >= 0)
                    ::close(ownedFd);
                walk.error = Error{"sandbox path escapes the chroot", 0, path};
                return walk;
            }
            --nested;
        } else
            ++nested;

        if (componentLen >= NAME_MAX) {
            if (ownedFd >= 0)
                ::close(ownedFd);
            walk.error = Error{"sandbox path component is too long", ENAMETOOLONG, path};
            return walk;
        }

        char component[NAME_MAX + 1];
        std::memcpy(component, path + begin, componentLen);
        component[componentLen] = '\0';

        int next = ::openat(parentFd, component, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next == -1) {
            if (errno != ENOENT) {
                if (ownedFd >= 0)
                    ::close(ownedFd);
                walk.error = fail("opening a directory component of a sandbox path", path);
                return walk;
            }

            /* Let the umask restrict the permissions. EEXIST is not handled on purpose:
               it would mean something is racing us, and this fails closed. */
            if (::mkdirat(parentFd, component, 0777) == -1) {
                if (ownedFd >= 0)
                    ::close(ownedFd);
                walk.error = fail("creating a directory component of a sandbox path", path);
                return walk;
            }

            next = ::openat(parentFd, component, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next == -1) {
                if (ownedFd >= 0)
                    ::close(ownedFd);
                walk.error = fail("opening a directory component of a sandbox path", path);
                return walk;
            }
        }

        if (ownedFd >= 0)
            ::close(ownedFd);
        ownedFd = next;
        parentFd = next;
    }

    walk.fd = ownedFd;
    walk.isRoot = nested == 0;
    return walk;
}

/** Offset of `path`'s final component. */
size_t basenameOffset(const char * path, size_t len)
{
    size_t at = 0;
    for (size_t i = 0; i < len; ++i)
        if (path[i] == '/')
            at = i + 1;
    return at;
}

} // namespace

Error bindPath(int chrootRootDirFd, const char * source, const char * target, bool optional)
{
    size_t targetLen = std::strlen(target);

    if (targetLen == 0 || target[0] == '/')
        return Error{"invalid path to bind mount in the chroot", 0, target};

    size_t base = basenameOffset(target, targetLen);
    const char * filename = target + base;
    size_t filenameLen = targetLen - base;

    /* Would never come from a dependency's path, but extra-sandbox-paths is user input. */
    if ((filenameLen == 1 && filename[0] == '.') || (filenameLen == 2 && filename[0] == '.' && filename[1] == '.'))
        return Error{"sandbox path to bind mount has an invalid filename", 0, target};

    int sourceFd = ::open(source, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (sourceFd == -1) {
        if (optional && (errno == ENOENT || errno == ENOTDIR))
            return {};
        return fail("getting attributes of a sandbox path", source);
    }

    struct stat st;
    if (::fstat(sourceFd, &st) == -1) {
        Error e = fail("getting attributes of a sandbox path", source);
        ::close(sourceFd);
        return e;
    }

    Error result;

    if (S_ISDIR(st.st_mode)) {
        auto walk = createDirsAndOpen(chrootRootDirFd, target, targetLen);
        if (walk.error)
            result = walk.error;
        else if (walk.isRoot || walk.fd < 0)
            /* The target must be a fresh directory, never the chroot root itself. */
            result = Error{"sandbox path escapes the chroot", 0, target};
        else
            result = bindByFd(sourceFd, walk.fd, target);

        if (walk.fd >= 0)
            ::close(walk.fd);

    } else if (S_ISLNK(st.st_mode)) {
        /* Symlinks cannot be bind-mounted, so recreate them. AT_EMPTY_PATH is implied by
           readlinkat on an O_PATH descriptor since Linux 2.6.39. */
        char linkTarget[PATH_MAX];
        ssize_t n = ::readlinkat(sourceFd, "", linkTarget, sizeof(linkTarget) - 1);
        if (n == -1)
            result = fail("reading a symlink in a sandbox path", source);
        else {
            linkTarget[n] = '\0';

            auto walk = createDirsAndOpen(chrootRootDirFd, target, base);
            int parentFd = walk.error ? -1 : (walk.fd >= 0 ? walk.fd : chrootRootDirFd);

            if (walk.error)
                result = walk.error;
            else if (::symlinkat(linkTarget, parentFd, filename) == -1)
                result = fail("creating a symlink in the sandbox", target);
            else {
                /* Carry the source's timestamps over, so the sandbox is not a source of
                   non-determinism for builders that look at them. */
                const struct timespec times[2] = {st.st_atim, st.st_mtim};
                if (::utimensat(parentFd, filename, times, AT_SYMLINK_NOFOLLOW) == -1)
                    result = fail("setting the timestamps of a symlink in the sandbox", target);
            }

            if (walk.fd >= 0)
                ::close(walk.fd);
        }

    } else {
        auto walk = createDirsAndOpen(chrootRootDirFd, target, base);
        int parentFd = walk.error ? -1 : (walk.fd >= 0 ? walk.fd : chrootRootDirFd);

        if (walk.error)
            result = walk.error;
        else {
            /* O_NOFOLLOW is strictly redundant next to O_CREAT|O_EXCL, which never
               follow a link, but it states the intent. */
            int destFd = ::openat(parentFd, filename, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0666);
            if (destFd == -1)
                result = fail("creating a regular file in the sandbox", target);
            else {
                result = bindByFd(sourceFd, destFd, target);
                ::close(destFd);
            }
        }

        if (walk.fd >= 0)
            ::close(walk.fd);
    }

    ::close(sourceFd);
    return result;
}

} // namespace nix::sandboxMount
