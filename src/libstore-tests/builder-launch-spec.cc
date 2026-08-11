#include "nix/store/build/builder-launch-spec.hh"

#include <gtest/gtest.h>

#include <sys/types.h>

namespace nix::launchSpec {

/* ----------------------------------------------------------------------------
 * round trip
 * --------------------------------------------------------------------------*/

TEST(BuilderLaunchSpec, roundTripsEveryFieldKind)
{
    Writer writer;
    writer.setString(Field::Builder, "/nix/store/x-bash/bin/bash");
    writer.setStringList(Field::Args, std::vector<std::string>{"bash", "-e", "builder.sh"});
    writer.setStringList(Field::Env, std::vector<std::string>{"PATH=/bin", "out=/nix/store/y"});
    writer.setString(Field::Chdir, "/build");
    writer.setU64(Field::SyncReadFd, 7);
    writer.setU64(Field::HandshakeFd, 2);

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    EXPECT_EQ(view->getString(Field::Builder), "/nix/store/x-bash/bin/bash");
    EXPECT_EQ(view->getString(Field::Chdir), "/build");
    EXPECT_EQ(view->getU64(Field::SyncReadFd), 7u);
    EXPECT_EQ(view->getU64(Field::HandshakeFd), 2u);

    auto args = view->getStringList(Field::Args);
    ASSERT_EQ(args.size(), 3u);
    EXPECT_EQ(args[0], "bash");
    EXPECT_EQ(args[1], "-e");
    EXPECT_EQ(args[2], "builder.sh");

    auto env = view->getStringList(Field::Env);
    ASSERT_EQ(env.size(), 2u);
    EXPECT_EQ(env[1], "out=/nix/store/y");
}

/* An unset field must be distinguishable from one set to the empty string --- the helper
   uses exactly that to tell "no chroot" from "chroot at /". */
TEST(BuilderLaunchSpec, unsetIsNotEmpty)
{
    Writer writer;
    writer.setString(Field::Chdir, "");

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    EXPECT_EQ(view->getString(Field::Chdir), "");
    EXPECT_FALSE(view->getString(Field::Builder).has_value());
    EXPECT_FALSE(view->getU64(Field::SyncReadFd).has_value());
    EXPECT_EQ(view->getStringList(Field::Args).size(), 0u);
}

/* Values that would break a naive length-prefixed or NUL-terminated encoding. Env values
   in particular are attacker-adjacent: they come from derivation attrs. */
TEST(BuilderLaunchSpec, handlesEmbeddedNulsAndEmptyElements)
{
    using namespace std::string_literals;
    auto nasty = "a\0b"s;

    Writer writer;
    writer.setStringList(Field::Env, std::vector<std::string>{"", nasty, ""});

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    auto env = view->getStringList(Field::Env);
    ASSERT_EQ(env.size(), 3u);
    EXPECT_EQ(env[0], "");
    EXPECT_EQ(env[1], nasty);
    EXPECT_EQ(env[1]->size(), 3u);
    EXPECT_EQ(env[2], "");
    EXPECT_FALSE(env[3].has_value());
}

/* The helper hands argv and envp straight to execve out of the mapping, so the writer's
   trailing NUL has to actually be there --- and a corrupted arena must not produce a
   pointer that execve then reads off the end of. */
TEST(BuilderLaunchSpec, cStringsPointIntoTheArenaAndAreTerminated)
{
    Writer writer;
    writer.setString(Field::Builder, "/bin/true");
    writer.setStringList(Field::Args, std::vector<std::string>{"true", "--version"});

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    const char * builder = view->getCString(Field::Builder);
    ASSERT_NE(builder, nullptr);
    EXPECT_STREQ(builder, "/bin/true");
    EXPECT_GE(reinterpret_cast<const std::byte *>(builder), arena.data());
    EXPECT_LT(reinterpret_cast<const std::byte *>(builder), arena.data() + arena.size());

    auto args = view->getStringList(Field::Args);
    ASSERT_EQ(args.size(), 2u);
    EXPECT_STREQ(args.cstr(0), "true");
    EXPECT_STREQ(args.cstr(1), "--version");
    EXPECT_EQ(args.cstr(2), nullptr);

    EXPECT_EQ(view->getCString(Field::Chdir), nullptr) << "unset must not be an empty C string";

    /* Overwrite the terminator: the length still looks fine, so only the explicit check
       stands between this and an unterminated execve argument. */
    auto copy = arena;
    Slot slot;
    std::memcpy(
        &slot, copy.data() + sizeof(Header) + sizeof(Slot) * static_cast<uint32_t>(Field::Builder), sizeof(slot));
    copy[sizeof(Header) + sizeof(Slot) * fieldCount + slot.offset + slot.len] = std::byte{'x'};

    auto corrupted = View::adopt(copy.data(), copy.size());
    ASSERT_TRUE(corrupted);
    EXPECT_EQ(corrupted->getString(Field::Builder), "/bin/true") << "the bytes are still there";
    EXPECT_EQ(corrupted->getCString(Field::Builder), nullptr) << "but it is no longer a C string";
}

/* Integer lists ride on the string-list encoding, so they inherit its bounds checking --
   and depend on it tolerating the embedded NULs that raw integers are full of. */
TEST(BuilderLaunchSpec, u64ListsRoundTrip)
{
    Writer writer;
    writer.setU64List(Field::SupplementaryGids, std::vector<gid_t>{30000, 0, 65534});
    writer.setU64List(Field::KeepFds, std::vector<int>{});

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    auto gids = view->getU64List(Field::SupplementaryGids);
    ASSERT_EQ(gids.size(), 3u);
    EXPECT_EQ(gids[0], 30000u);
    EXPECT_EQ(gids[1], 0u) << "a zero gid is a value, not an absence";
    EXPECT_EQ(gids[2], 65534u);
    EXPECT_FALSE(gids[3].has_value());

    EXPECT_TRUE(view->getU64List(Field::KeepFds).empty());
    EXPECT_TRUE(view->getU64List(Field::Args).empty()) << "unset reads as empty";
}

/* A field written as one kind and read as another must fail closed rather than return
   garbage: the wire format is untyped, so the accessor is the only type check there is. */
TEST(BuilderLaunchSpec, wrongAccessorKindFailsClosed)
{
    Writer writer;
    writer.setString(Field::Builder, "/bin/true");
    writer.setU64(Field::Umask, 0022);

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);

    EXPECT_FALSE(view->getU64(Field::Builder).has_value()) << "a 9-byte string is not a u64";
    EXPECT_TRUE(view->getU64List(Field::Umask).empty());
}

TEST(BuilderLaunchSpec, laterSetWins)
{
    Writer writer;
    writer.setString(Field::Builder, "/first");
    writer.setString(Field::Builder, "/second");

    auto arena = writer.finish();
    auto view = View::adopt(arena.data(), arena.size());
    ASSERT_TRUE(view);
    EXPECT_EQ(view->getString(Field::Builder), "/second");
}

/* ----------------------------------------------------------------------------
 * rejection
 * --------------------------------------------------------------------------*/

TEST(BuilderLaunchSpec, rejectsMalformedArenas)
{
    Writer writer;
    writer.setString(Field::Builder, "/nix/store/x-bash/bin/bash");
    auto good = writer.finish();

    EXPECT_FALSE(View::adopt(good.data(), 0).has_value());
    EXPECT_FALSE(View::adopt(good.data(), sizeof(Header)).has_value()) << "too small for its own slot table";

    /* Truncation must fail even though the header still parses: totalSize is checked
       against the mapping, so a short read cannot become an out-of-bounds one. */
    EXPECT_FALSE(View::adopt(good.data(), good.size() - 1).has_value());

    auto corrupt = [&](size_t offset, uint64_t value, size_t width) {
        auto copy = good;
        std::memcpy(copy.data() + offset, &value, width);
        return copy;
    };

    auto badMagic = corrupt(offsetof(Header, magic), magic ^ 1, sizeof(uint64_t));
    EXPECT_FALSE(View::adopt(badMagic.data(), badMagic.size()).has_value());

    auto badVersion = corrupt(offsetof(Header, version), formatVersion + 1, sizeof(uint32_t));
    EXPECT_FALSE(View::adopt(badVersion.data(), badVersion.size()).has_value());

    /* A field appended without bumping the version would otherwise be misread rather
       than rejected. */
    auto badCount = corrupt(offsetof(Header, fieldCount), fieldCount + 1, sizeof(uint32_t));
    EXPECT_FALSE(View::adopt(badCount.data(), badCount.size()).has_value());
}

/* A slot pointing past the end must read as absent, not as a wild pointer. adopt()
   cannot catch this on its own --- it validates the envelope, not every offset --- so
   the accessors carry the bounds check. */
TEST(BuilderLaunchSpec, outOfRangeSlotReadsAsAbsent)
{
    Writer writer;
    writer.setString(Field::Builder, "/nix/store/x-bash/bin/bash");
    writer.setStringList(Field::Args, std::vector<std::string>{"bash"});
    auto arena = writer.finish();

    auto slotAt = [&](Field field) {
        return sizeof(Header) + sizeof(Slot) * static_cast<uint32_t>(field);
    };

    {
        auto copy = arena;
        Slot wild{0xffff0000u, 16};
        std::memcpy(copy.data() + slotAt(Field::Builder), &wild, sizeof(wild));
        auto view = View::adopt(copy.data(), copy.size());
        ASSERT_TRUE(view);
        EXPECT_FALSE(view->getString(Field::Builder).has_value());
    }

    auto withElementCount = [&](uint32_t count) {
        auto copy = arena;
        Slot argsSlot;
        std::memcpy(&argsSlot, copy.data() + slotAt(Field::Args), sizeof(argsSlot));
        std::memcpy(
            copy.data() + sizeof(Header) + sizeof(Slot) * fieldCount + argsSlot.offset, &count, sizeof(count));
        return copy;
    };

    {
        /* A plausible offset with an implausible element count: the entry table would run
           off the end long before any element is dereferenced. */
        auto copy = withElementCount(0x0fffffffu);
        auto view = View::adopt(copy.data(), copy.size());
        ASSERT_TRUE(view);
        EXPECT_EQ(view->getStringList(Field::Args).size(), 0u);
    }

    {
        /* The interesting count is not the largest one but the one whose entry table
           *wraps* --- 0x20000000 * sizeof(Slot) is exactly 2^32, so a 32-bit length
           computation would compute zero here and accept the list. */
        auto copy = withElementCount(0x20000000u);
        auto view = View::adopt(copy.data(), copy.size());
        ASSERT_TRUE(view);
        EXPECT_EQ(view->getStringList(Field::Args).size(), 0u);
    }
}

/* ----------------------------------------------------------------------------
 * transport
 * --------------------------------------------------------------------------*/

#ifdef __linux__

TEST(BuilderLaunchSpec, survivesASealedMemfd)
{
    Writer writer;
    writer.setString(Field::Builder, "/nix/store/x-bash/bin/bash");
    writer.setStringList(Field::Args, std::vector<std::string>{"bash", "-e"});
    writer.setU64(Field::SyncReadFd, 9);

    auto arena = writer.finish();
    int fd = toSealedMemfd(arena);
    ASSERT_NE(fd, -1) << std::strerror(errno);

    auto mapping = Mapping::map(fd);
    ASSERT_TRUE(mapping.valid());

    EXPECT_EQ(mapping.view().getString(Field::Builder), "/nix/store/x-bash/bin/bash");
    EXPECT_EQ(mapping.view().getStringList(Field::Args).size(), 2u);
    EXPECT_EQ(mapping.view().getU64(Field::SyncReadFd), 9u);

    /* The seal is the point: the helper's mapping cannot be changed underneath it after
       the launch, so nothing needs to re-validate. */
    char byte = 0;
    EXPECT_EQ(pwrite(fd, &byte, 1, 0), -1);
    EXPECT_EQ(errno, EPERM);

    close(fd);
}

TEST(BuilderLaunchSpec, memfdSurvivesExec)
{
    Writer writer;
    writer.setString(Field::Builder, "/nix/store/x-bash/bin/bash");

    auto arena = writer.finish();
    int fd = toSealedMemfd(arena);
    ASSERT_NE(fd, -1) << std::strerror(errno);

    /* memfd_create sets CLOEXEC, which is right for every fd except the one the helper is
       meant to read. Clearing it is the caller's job at launch time, so prove it works. */
    ASSERT_NE(fcntl(fd, F_GETFD) & FD_CLOEXEC, 0);
    ASSERT_NE(fcntl(fd, F_SETFD, 0), -1);
    EXPECT_EQ(fcntl(fd, F_GETFD) & FD_CLOEXEC, 0);

    auto mapping = Mapping::map(fd);
    EXPECT_TRUE(mapping.valid());

    close(fd);
}

TEST(BuilderLaunchSpec, mapRejectsGarbage)
{
    int fd = memfd_create("not-a-spec", MFD_CLOEXEC);
    ASSERT_NE(fd, -1);
    const char junk[] = "definitely not a launch spec, not even close";
    ASSERT_EQ(write(fd, junk, sizeof(junk)), static_cast<ssize_t>(sizeof(junk)));

    auto mapping = Mapping::map(fd);
    EXPECT_FALSE(mapping.valid());

    close(fd);
}

#endif

} // namespace nix::launchSpec
