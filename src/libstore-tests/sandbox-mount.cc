#include "nix/store/build/sandbox-mount.hh"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nix::sandboxMount {

/* These tests are about what `bindPath` REFUSES. The mounts themselves need
   CAP_SYS_ADMIN and are covered by the sandboxed functional tests; every case below
   fails, or is meant to fail, before any mount is attempted --- which is exactly where a
   path-traversal bug would live.

   libstore's `doBind` now delegates here too, so these cover the ordinary sandboxed
   build path as well as the helper's. They pin the properties that keep it safe rather
   than its lines. */

namespace {

struct TempDir
{
    std::string path;
    int fd = -1;

    TempDir()
    {
        char t[] = "/tmp/nix-sandbox-mount-test.XXXXXX";
        path = ::mkdtemp(t);
        fd = ::open(path.c_str(), O_DIRECTORY | O_CLOEXEC);
    }

    ~TempDir()
    {
        if (fd >= 0)
            ::close(fd);
        std::string cmd = "rm -rf '" + path + "'";
        [[maybe_unused]] int rc = std::system(cmd.c_str());
    }

    std::string operator/(const char * name) const
    {
        return path + "/" + name;
    }
};

} // namespace

TEST(SandboxMount, rejectsTargetsThatAreNotRelativeNames)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    EXPECT_TRUE(bindPath(root.fd, "/etc/hosts", "", false)) << "empty target";
    EXPECT_TRUE(bindPath(root.fd, "/etc/hosts", "/absolute", false)) << "absolute target";
    EXPECT_TRUE(bindPath(root.fd, "/etc/hosts", "a/b/.", false)) << "trailing .";
    EXPECT_TRUE(bindPath(root.fd, "/etc/hosts", "a/b/..", false)) << "trailing ..";
}

/* `..` must be accounted for, not resolved. Anything else lets a target spelled
   `a/../../escape` land outside the chroot --- and extra-sandbox-paths is user input. */
TEST(SandboxMount, refusesToClimbAboveTheChrootRoot)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    /* `what` is a printf format taking the path, so match on the wording rather than
       the whole string --- the format's shape is libstore's business, the refusal is
       ours. */
    auto escaped = [](const Error & e) {
        return e && std::strstr(e.what, "escapes the chroot") != nullptr;
    };

    EXPECT_TRUE(escaped(bindPath(root.fd, "/etc/hosts", "../escaped", false)));
    EXPECT_TRUE(escaped(bindPath(root.fd, "/etc/hosts", "a/../../escaped", false)));

    /* Balanced `..` stays inside and must NOT be refused, or legitimate paths break. */
    auto err = bindPath(root.fd, "/nonexistent-source-xyz", "a/b/../c/file", true);
    EXPECT_FALSE(err) << "a balanced .. is legal; this should skip on the missing source";
    struct stat st;
    EXPECT_EQ(::fstatat(root.fd, "a", &st, 0), 0) << "and the walk should not have run yet";
}

/* Targeting the chroot root itself would bind over the whole sandbox. */
TEST(SandboxMount, refusesToBindOntoTheRootItself)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    auto err = bindPath(root.fd, "/tmp", "a/..", false);
    ASSERT_TRUE(err) << "resolves to the root";
}

/* The whole point of O_NOFOLLOW on every component: a symlink planted in the target path
   must fail the walk, not redirect it somewhere outside the chroot. */
TEST(SandboxMount, willNotTraverseASymlinkedComponent)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    /* Point the trap somewhere writable rather than at /etc, so that "nothing was
       created through the link" is a check this test can actually make. */
    TempDir outside;
    ASSERT_EQ(::symlinkat(outside.path.c_str(), root.fd, "sneaky"), 0);

    auto err = bindPath(root.fd, "/etc/hosts", "sneaky/escaped", false);
    ASSERT_TRUE(err);
    /* ENOTDIR rather than ELOOP: with O_DIRECTORY the kernel rejects the symlink as
       not-a-directory before the O_NOFOLLOW check reports a link. Either is a refusal,
       which is the property that matters, and it matches what libstore's doBind gets
       from the same flags. */
    EXPECT_TRUE(err.errNo == ENOTDIR || err.errNo == ELOOP)
        << "the symlinked component must be refused, got: " << std::strerror(err.errNo);

    /* The point of the refusal: nothing may appear on the far side of the link. Checking
       through `root.fd` would resolve the symlink itself and prove nothing, so look
       directly at the directory it targets. */
    struct stat st;
    EXPECT_NE(::stat((outside / "escaped").c_str(), &st), 0)
        << "the walk created something outside the chroot";
}

TEST(SandboxMount, optionalSourcesAreSkippedButRequiredOnesAreNot)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    EXPECT_FALSE(bindPath(root.fd, "/nonexistent-source-xyz", "target", true));

    auto err = bindPath(root.fd, "/nonexistent-source-xyz", "target", false);
    ASSERT_TRUE(err);
    EXPECT_EQ(err.errNo, ENOENT);
}

/* Symlink sources are recreated rather than bind-mounted, which needs no privilege --- so
   this is the one success path that can be asserted in a unit test. */
TEST(SandboxMount, recreatesSymlinkSourcesWithoutFollowingThem)
{
    TempDir source, root;
    ASSERT_GE(root.fd, 0);

    ASSERT_EQ(::symlink("/some/where/else", (source / "link").c_str()), 0);

    auto err = bindPath(root.fd, (source / "link").c_str(), "nested/dir/link", false);
    ASSERT_FALSE(err) << err.what << ": " << std::strerror(err.errNo);

    char buf[256];
    ssize_t n = ::readlinkat(root.fd, "nested/dir/link", buf, sizeof(buf) - 1);
    ASSERT_GT(n, 0);
    buf[n] = '\0';
    EXPECT_STREQ(buf, "/some/where/else") << "the link must be copied, not resolved";

    /* The intermediate directories should have been created along the way. */
    struct stat st;
    EXPECT_EQ(::fstatat(root.fd, "nested/dir", &st, AT_SYMLINK_NOFOLLOW), 0);
    EXPECT_TRUE(S_ISDIR(st.st_mode));
}

/* A regular-file source gets an empty file created to mount onto. Without privilege the
   mount then fails, but reaching that point proves the file half of the walk works. */
TEST(SandboxMount, createsAMountpointFileForNonDirectorySources)
{
    TempDir source, root;
    ASSERT_GE(root.fd, 0);

    int fd = ::open((source / "file").c_str(), O_CREAT | O_WRONLY, 0644);
    ASSERT_GE(fd, 0);
    ::close(fd);

    auto err = bindPath(root.fd, (source / "file").c_str(), "nested/file", false);

    struct stat st;
    EXPECT_EQ(::fstatat(root.fd, "nested/file", &st, AT_SYMLINK_NOFOLLOW), 0)
        << "the mountpoint file must exist even when the mount itself fails";
    EXPECT_TRUE(S_ISREG(st.st_mode));

    if (err)
        EXPECT_TRUE(err.errNo == EPERM || err.errNo == EACCES || err.errNo == ENOSYS)
            << "unprivileged bind should fail with a permission error, got: " << std::strerror(err.errNo);
}

TEST(SandboxMount, rejectsOverlongComponents)
{
    TempDir root;
    ASSERT_GE(root.fd, 0);

    std::string huge(NAME_MAX + 10, 'x');
    auto err = bindPath(root.fd, "/tmp", (huge + "/x").c_str(), false);
    ASSERT_TRUE(err);
    EXPECT_EQ(err.errNo, ENAMETOOLONG);
}

} // namespace nix::sandboxMount
