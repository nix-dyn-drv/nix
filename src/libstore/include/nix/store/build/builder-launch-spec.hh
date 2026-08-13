#pragma once
/**
 * @file
 *
 * Wire format for the spec handed to `nix-launch-builder` across `execve`.
 *
 * **This header must stay dependency-free**: libc and the standard library only, no
 * libstore, no libutil, no nlohmann. The launch helper includes it and links neither ---
 * dragging libstore's `DT_NEEDED` set (sqlite, curl, openssl, boost) and its static
 * initializers into a per-build `execve` would plausibly cost more than the `fork` the
 * whole exercise is trying to avoid.
 *
 * ## Why not JSON
 *
 * Today's `fork` serialises *nothing*: the child inherits the entire configuration
 * through copy-on-write memory. Anything we serialise is therefore new cost, created by
 * the exec design and subtracted directly from the win it exists to produce. At
 * Chromium-scale input counts the sandbox mount list alone runs to hundreds of
 * kilobytes per build, and encoding plus parsing that as JSON costs milliseconds --- to
 * hand data to a process that reads it once and execs.
 *
 * So: a flat arena in a `memfd`, mapped and read in place. Zero parse, zero copy, and
 * the pages are shared with the producer rather than re-read. `memfd` over a temp file
 * because it survives `exec`, needs no filesystem and no cleanup path, and can be sealed
 * immutable before the launch.
 *
 * ## Layout
 *
 *     [ Header      ]  fixed POD, memcpy'd out --- never cast in place
 *     [ Slot[Count] ]  one {offset, len} per Field, 4-byte aligned
 *     [ blob        ]  all payload bytes
 *
 * Only the header is a POD read; the variable region is addressed exclusively as bytes
 * and handed out as `string_view`, so there is no alignment or strict-aliasing exposure.
 * Field access is O(1) via the slot table.
 *
 * Adding a field means appending to `Field` and bumping `formatVersion`. The count is
 * checked at map time too, so forgetting the bump is caught rather than misparsed.
 */

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef __linux__
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/mman.h>
#  include <unistd.h>
#endif

namespace nix::launchSpec {

/**
 * Every field the helper can read. Append only; bump `formatVersion` when you do.
 *
 * Values are untyped on the wire --- the accessor you call decides how the bytes are
 * read --- so the reader and writer must agree on a field's kind. The comment on each
 * entry is that agreement.
 */
enum class Field : uint32_t {
    Builder,     ///< string: absolute path to execve
    Args,        ///< string list: argv, including argv[0]
    Env,         ///< string list: "K=V", already rewritten
    Chdir,       ///< string: cwd, as seen after any chroot
    SyncReadFd,  ///< u64: fd to read the parent's go-ahead byte from, before any mount
    HandshakeFd, ///< u64: fd to report setup success or failure on
    Umask,       ///< u64: umask to set before exec
    Uid,         ///< u64: setuid target; absent means leave credentials alone
    Gid,         ///< u64: setgid target, required whenever Uid is present
    SupplementaryGids, ///< u64 list: passed to setgroups before dropping privilege
    SetSupplementaryGids, ///< u64: nonzero to call setgroups at all; see the helper
    KeepFds,           ///< u64 list: fds to spare when closing inherited descriptors
    DisableCoreDumps,  ///< u64: nonzero to set RLIMIT_CORE to 0

    /* Chroot sandbox. All absent on the non-chroot path, which is how the helper tells
       the two apart: no ChrootRootDir means no sandbox to build. */

    ChrootRootDir,  ///< string: the sandbox root, on the host
    ChrootStoreDir, ///< string: the store inside it, marked MS_SHARED for recursive-nix
    MountSources,   ///< string list: what to bind, host paths
    MountTargets,   ///< string list: where, relative to ChrootRootDir; parallel to sources
    MountOptional,  ///< u64 list: nonzero to skip a missing source; parallel to sources
    CreateDirs,     ///< string list: directories to create first, relative to the root
    SymlinkPaths,   ///< string list: symlinks to create, relative to the root
    SymlinkTargets, ///< string list: what they point at; parallel to SymlinkPaths
    PrivateNetwork, ///< u64: nonzero to bring up loopback in the new net namespace
    SandboxShmSize, ///< string: size= option for the /dev/shm tmpfs
    MountSysfs,     ///< u64: nonzero to mount sysfs, needed by uid-range builds
    MountDevPts,    ///< u64: nonzero to mount a private devpts instance
    UnshareCgroup,  ///< u64: nonzero to unshare the cgroup namespace before pivoting
    MakeEtcReadOnly, ///< u64: nonzero to chmod /etc 0555 once it is populated

    /* 7b-2a: sandbox state that must cross the exec boundary once the pre-exec
       child stops running libstore code. All absent => the child applied them
       before exec (the pre-7b-2a layout); the helper skips what it does not
       find. */

    SeccompBpf,       ///< bytes: pre-compiled BPF program (seccomp_export_bpf), 8-byte insns
    NoNewPrivs,       ///< u64: nonzero to set PR_SET_NO_NEW_PRIVS before installing the filter
    PersonalityFlags, ///< u64: bit0 PER_LINUX32, bit1 UNAME26, bit2 ADDR_NO_RANDOMIZE — decided daemon-side
    LandlockScoped,   ///< u64: `landlock_ruleset_attr::scoped` mask; absent or 0 means apply no ruleset

    Count, ///< not a field
};

inline constexpr uint32_t fieldCount = static_cast<uint32_t>(Field::Count);

/** "NIXLNCH" plus a NUL, little-endian. */
inline constexpr uint64_t magic = 0x00'48'43'4e'4c'58'49'4eULL;

inline constexpr uint32_t formatVersion = 5;

/** Slot offset meaning "this field was never set", distinct from "set to empty". */
inline constexpr uint32_t absent = 0xffffffffu;

struct Slot
{
    uint32_t offset;
    uint32_t len;
};

struct Header
{
    uint64_t magic;
    uint32_t version;
    uint32_t fieldCount;
    uint64_t totalSize;
};

static_assert(sizeof(Header) == 24, "Header is a wire structure; changing it is a format break");
static_assert(sizeof(Slot) == 8, "Slot is a wire structure; changing it is a format break");

namespace detail {

inline constexpr size_t slotTableOffset = sizeof(Header);

inline constexpr size_t blobOffset = slotTableOffset + sizeof(Slot) * fieldCount;

/** Encoded length of a string list: a count, then one {offset,len} pair per element. */
inline constexpr size_t listHeaderSize = sizeof(uint32_t);

} // namespace detail

/**
 * Read side. Wraps a mapping produced by `Writer`; hands out views into it, so every
 * result borrows from the mapping and must not outlive it.
 *
 * All accessors are total: a malformed or truncated arena yields absent/empty rather
 * than reading out of bounds. `map()` has already rejected the grossly wrong cases, but
 * these are the last line before a bad offset becomes a wild read.
 */
class View
{
    const std::byte * data = nullptr;
    size_t size = 0;

    const Slot * slots() const
    {
        return reinterpret_cast<const Slot *>(data + detail::slotTableOffset);
    }

    /**
     * Bounds-checked byte range for a slot, or nullopt if absent or out of range.
     *
     * `len` is deliberately `size_t`: the only computed length here is a list's entry
     * table, and at `uint32_t` a crafted element count could wrap that product down to a
     * small value and be accepted. Individual element reads are bounds-checked too, so
     * this is about `size()` telling the truth rather than about memory safety.
     */
    std::optional<std::string_view> range(uint32_t offset, size_t len) const
    {
        if (offset == absent)
            return std::nullopt;
        size_t begin = detail::blobOffset + offset;
        if (begin > size || len > size - begin)
            return std::nullopt;
        return std::string_view{reinterpret_cast<const char *>(data + begin), len};
    }

    /** A slot's bytes as a C string, checking that the writer's terminator is present. */
    const char * terminated(Slot slot) const
    {
        auto withNul = range(slot.offset, static_cast<size_t>(slot.len) + 1);
        if (!withNul || withNul->back() != '\0')
            return nullptr;
        return withNul->data();
    }

public:

    View() = default;

    /**
     * Validate and adopt an arena. Does not take ownership of the memory.
     *
     * Rejects: wrong magic, wrong version, a field count that disagrees with this build,
     * a total size that disagrees with the mapping, and anything too small to hold its
     * own slot table.
     */
    static std::optional<View> adopt(const void * mapping, size_t mappingSize)
    {
        if (mappingSize < detail::blobOffset)
            return std::nullopt;

        Header header;
        std::memcpy(&header, mapping, sizeof(header));

        if (header.magic != magic || header.version != formatVersion || header.fieldCount != fieldCount)
            return std::nullopt;
        if (header.totalSize != mappingSize)
            return std::nullopt;

        View view;
        view.data = static_cast<const std::byte *>(mapping);
        view.size = mappingSize;
        return view;
    }

    bool valid() const
    {
        return data != nullptr;
    }

    /** A string field, or nullopt if it was never set. */
    std::optional<std::string_view> getString(Field field) const
    {
        auto slot = slots()[static_cast<uint32_t>(field)];
        return range(slot.offset, slot.len);
    }

    /**
     * A string field as a NUL-terminated C string, pointing into the arena --- which is
     * what lets the helper pass `argv`/`envp` to `execve` without copying anything.
     *
     * nullptr if the field is unset, or if the terminator the writer appends is not
     * where it should be: a corrupted arena must not hand out an unterminated string for
     * `execve` to run off the end of.
     *
     * A value with an embedded NUL will be truncated at it by `execve`. That is a
     * property of `execve`, not of this encoding --- `getString` returns the full bytes.
     */
    const char * getCString(Field field) const
    {
        auto slot = slots()[static_cast<uint32_t>(field)];
        return terminated(slot);
    }

    /** An integer field, or nullopt if unset or malformed. */
    std::optional<uint64_t> getU64(Field field) const
    {
        auto bytes = getString(field);
        if (!bytes || bytes->size() != sizeof(uint64_t))
            return std::nullopt;
        uint64_t value;
        std::memcpy(&value, bytes->data(), sizeof(value));
        return value;
    }

    /**
     * A list-of-strings field. Absent and empty both read as size 0 --- no caller so far
     * needs to tell them apart, and pretending otherwise would invite a distinction
     * nobody maintains.
     */
    class StringList
    {
        friend class View;
        const View * owner = nullptr;
        uint32_t base = 0;
        uint32_t count = 0;

    public:

        uint32_t size() const
        {
            return count;
        }

        bool empty() const
        {
            return count == 0;
        }

    private:

        /** Element `i`'s slot, or nullopt if the arena's internal offsets don't hold up. */
        std::optional<Slot> slotAt(uint32_t i) const
        {
            if (i >= count)
                return std::nullopt;
            size_t entryOffset = base + detail::listHeaderSize + static_cast<size_t>(i) * sizeof(Slot);
            if (entryOffset >= absent)
                return std::nullopt;
            auto raw = owner->range(static_cast<uint32_t>(entryOffset), sizeof(Slot));
            if (!raw)
                return std::nullopt;
            Slot slot;
            std::memcpy(&slot, raw->data(), sizeof(slot));
            return slot;
        }

    public:

        /** Element `i`, or nullopt if the arena's internal offsets are inconsistent. */
        std::optional<std::string_view> operator[](uint32_t i) const
        {
            auto slot = slotAt(i);
            if (!slot)
                return std::nullopt;
            return owner->range(slot->offset, slot->len);
        }

        /** Element `i` as a C string pointing into the arena. See `View::getCString`. */
        const char * cstr(uint32_t i) const
        {
            auto slot = slotAt(i);
            if (!slot)
                return nullptr;
            return owner->terminated(*slot);
        }
    };

    /**
     * A list of integers, encoded as a string list of raw 8-byte values.
     *
     * Reusing the string-list encoding rather than adding a second container shape keeps
     * one bounds-checked path instead of two --- and the string list already tolerates
     * embedded NULs, which raw integers are full of.
     */
    class U64List
    {
        friend class View;
        StringList bytes;

    public:

        uint32_t size() const
        {
            return bytes.size();
        }

        bool empty() const
        {
            return bytes.empty();
        }

        std::optional<uint64_t> operator[](uint32_t i) const
        {
            auto raw = bytes[i];
            if (!raw || raw->size() != sizeof(uint64_t))
                return std::nullopt;
            uint64_t value;
            std::memcpy(&value, raw->data(), sizeof(value));
            return value;
        }
    };

    U64List getU64List(Field field) const
    {
        U64List list;
        list.bytes = getStringList(field);
        return list;
    }

    StringList getStringList(Field field) const
    {
        StringList list;
        auto slot = slots()[static_cast<uint32_t>(field)];
        auto header = range(slot.offset, detail::listHeaderSize);
        if (!header)
            return list;
        uint32_t count;
        std::memcpy(&count, header->data(), sizeof(count));
        /* Reject a count whose entry table cannot fit --- a truncated arena must not turn
           into a loop over wild offsets. */
        if (!range(slot.offset, detail::listHeaderSize + count * sizeof(Slot)))
            return list;
        list.owner = this;
        list.base = slot.offset;
        list.count = count;
        return list;
    }
};

/**
 * Write side. Runs in the daemon, where allocation is fine --- unlike the clone child,
 * which never touches this.
 *
 * Setting a field twice overwrites the slot; the superseded bytes stay in the blob. That
 * is deliberate: callers build a spec once, and a compaction pass would buy nothing but
 * a way to be wrong.
 */
class Writer
{
    std::vector<std::byte> blob;
    std::vector<Slot> slotTable{fieldCount, Slot{absent, 0}};

    uint32_t append(const void * bytes, size_t len)
    {
        auto offset = static_cast<uint32_t>(blob.size());
        auto * begin = static_cast<const std::byte *>(bytes);
        blob.insert(blob.end(), begin, begin + len);
        return offset;
    }

    /**
     * Append a string with a trailing NUL that is *not* counted in its length.
     *
     * That one byte is what lets `getCString` hand the arena's own memory straight to
     * `execve`, instead of the helper copying every argument and environment entry out
     * just to terminate it. `string_view` results are unaffected by it.
     */
    uint32_t appendString(std::string_view value)
    {
        auto offset = append(value.data(), value.size());
        blob.push_back(std::byte{0});
        return offset;
    }

    void setSlot(Field field, uint32_t offset, size_t len)
    {
        slotTable[static_cast<uint32_t>(field)] = Slot{offset, static_cast<uint32_t>(len)};
    }

public:

    void setString(Field field, std::string_view value)
    {
        setSlot(field, appendString(value), value.size());
    }

    void setU64(Field field, uint64_t value)
    {
        setSlot(field, append(&value, sizeof(value)), sizeof(value));
    }

    template<typename Strings>
    void setStringList(Field field, const Strings & values)
    {
        auto count = static_cast<uint32_t>(std::size(values));

        /* Reserve the entry table first, then append the payloads and backfill --- the
           entries must be contiguous, and appending a payload would otherwise split
           them. */
        uint32_t base = append(&count, sizeof(count));
        uint32_t entries = static_cast<uint32_t>(blob.size());
        blob.resize(blob.size() + count * sizeof(Slot));

        uint32_t i = 0;
        for (const auto & value : values) {
            std::string_view sv{value};
            Slot slot{appendString(sv), static_cast<uint32_t>(sv.size())};
            std::memcpy(blob.data() + entries + i * sizeof(Slot), &slot, sizeof(slot));
            ++i;
        }

        setSlot(field, base, blob.size() - base);
    }

    /** See `View::U64List` for why this rides on the string-list encoding. */
    template<typename Ints>
    void setU64List(Field field, const Ints & values)
    {
        std::vector<std::string> packed;
        packed.reserve(std::size(values));
        for (auto value : values) {
            uint64_t wide = static_cast<uint64_t>(value);
            packed.emplace_back(reinterpret_cast<const char *>(&wide), sizeof(wide));
        }
        setStringList(field, packed);
    }

    /** Serialise to a contiguous arena. `View::adopt` reads exactly this. */
    std::vector<std::byte> finish() const
    {
        Header header{
            .magic = magic,
            .version = formatVersion,
            .fieldCount = fieldCount,
            .totalSize = detail::blobOffset + blob.size(),
        };

        std::vector<std::byte> out(header.totalSize);
        std::memcpy(out.data(), &header, sizeof(header));
        std::memcpy(out.data() + detail::slotTableOffset, slotTable.data(), sizeof(Slot) * fieldCount);
        std::memcpy(out.data() + detail::blobOffset, blob.data(), blob.size());
        return out;
    }
};

#ifdef __linux__

/**
 * Transport. Lives here rather than in the caller because "swap the encoding by editing
 * one file" only holds if the file also owns how the bytes travel.
 *
 * These report failure through `errno` and a sentinel return, not exceptions: the helper
 * side has no libstore to throw from, and the daemon side wants to attach its own
 * context anyway.
 */

/**
 * Copy an arena into a sealed anonymous file.
 *
 * @return an fd the caller owns, or -1 with `errno` set. The result is sealed against
 * further writes and resizing, so the mapping the helper takes is immutable --- and
 * because it is a `memfd` it survives `exec` with no filesystem involved and nothing to
 * clean up on the failure paths.
 */
inline int toSealedMemfd(const std::vector<std::byte> & arena)
{
    int fd = ::memfd_create("nix-launch-spec", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd == -1)
        return -1;

    size_t written = 0;
    while (written < arena.size()) {
        ssize_t n = ::write(fd, arena.data() + written, arena.size() - written);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            int saved = errno;
            ::close(fd);
            errno = saved;
            return -1;
        }
        written += static_cast<size_t>(n);
    }

    if (::fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) == -1) {
        int saved = errno;
        ::close(fd);
        errno = saved;
        return -1;
    }

    return fd;
}

/** An arena mapped read-only, with the `View` that borrows from it. */
class Mapping
{
    void * addr = nullptr;
    size_t len = 0;
    View view_;

public:

    Mapping() = default;
    Mapping(const Mapping &) = delete;
    Mapping & operator=(const Mapping &) = delete;

    Mapping(Mapping && other) noexcept
        : addr(other.addr)
        , len(other.len)
        , view_(other.view_)
    {
        other.addr = nullptr;
        other.len = 0;
        other.view_ = View{};
    }

    ~Mapping()
    {
        if (addr)
            ::munmap(addr, len);
    }

    /** Map and validate. On failure the result is `!valid()`, with `errno` set if the
        failure was a syscall rather than a rejected arena. */
    static Mapping map(int fd)
    {
        Mapping mapping;

        off_t size = ::lseek(fd, 0, SEEK_END);
        if (size <= 0)
            return mapping;

        void * addr = ::mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_PRIVATE, fd, 0);
        if (addr == MAP_FAILED)
            return mapping;

        auto view = View::adopt(addr, static_cast<size_t>(size));
        if (!view) {
            ::munmap(addr, static_cast<size_t>(size));
            errno = EINVAL;
            return mapping;
        }

        mapping.addr = addr;
        mapping.len = static_cast<size_t>(size);
        mapping.view_ = *view;
        return mapping;
    }

    bool valid() const
    {
        return addr != nullptr;
    }

    const View & view() const
    {
        return view_;
    }
};

#endif

} // namespace nix::launchSpec
