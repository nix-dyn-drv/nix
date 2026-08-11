#pragma once
/**
 * @file
 *
 * Bind-mounting paths into a chroot, without depending on anything.
 *
 * This is a dependency-free restatement of `doBind` from
 * `libstore/linux/build/linux-derivation-builder.cc`. It exists because
 * `nix-launch-builder` performs the sandbox's mounts after `exec`, and **measurement says
 * it cannot link libstore or even libutil to reuse the original**: against a direct
 * `fork`+`exec`, the libc-only helper adds 125 µs per build, linking `libnixutil` adds
 * 1918 µs, and linking both adds 4198 µs. 1.9 ms per build is more than the page-table
 * copying the whole exercise exists to remove, so reuse-by-linking would spend the win to
 * save the work.
 *
 * Note carefully that all of those numbers are for **shared** libraries --- the cost is
 * loading, relocating and running initializers, not the code itself. Compiling this
 * translation unit into both libstore and the helper, or extracting it plus its
 * neighbours into a small static archive, costs nothing at run time and is the intended
 * destination. It is kept in its own file, with a C-shaped interface and no libstore
 * types, precisely so that step is a change of call site rather than another rewrite.
 *
 * **Until then this is a second implementation of the most escape-sensitive function in
 * the sandbox**, so it follows the original structurally rather than cleverly: same
 * order, same `O_NOFOLLOW` on every component, same refusal to resolve a symlink, same
 * `..` accounting, same fail-closed on a racing `mkdirat`. Divergence here is a sandbox
 * escape, not a bug. When changing one, change both.
 */

#include <cstddef>

namespace nix::sandboxMount {

/**
 * A failure, reported by value because the two callers need opposite things from it:
 * libstore wants to throw, and the helper --- which may be running in a shared address
 * space --- must not allocate.
 *
 * `what` is a printf-style format taking exactly one `%s`, which is `path`. It is a
 * format rather than a description so that both callers can reproduce libstore's
 * original wording verbatim --- the position of the path varies between messages, and
 * the functional suite greps for the exact text. `path` borrows from the caller's
 * storage (the launch-spec mapping, in the helper's case) and must not outlive it.
 */
struct Error
{
    const char * what = nullptr;
    int errNo = 0;
    const char * path = nullptr;

    explicit operator bool() const
    {
        return what != nullptr;
    }
};

/**
 * Bind `source` into the chroot at `target`, which is relative to `chrootRootDirFd`.
 *
 * Directories are bind-mounted, symlinks are recreated (they cannot be bind-mounted),
 * and everything else is bind-mounted onto a freshly created empty file. Missing sources
 * are skipped without error when @p optional.
 *
 * Every path component is opened `O_NOFOLLOW`, and `..` may never take the path above
 * the chroot root: `target` is attacker-influenced via `extra-sandbox-paths`.
 */
Error bindPath(int chrootRootDirFd, const char * source, const char * target, bool optional);

} // namespace nix::sandboxMount
