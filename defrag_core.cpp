#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <limits.h>
#include <memory>
#include <mutex>
#include <thread>
#include <spawn.h>
#include <poll.h>
#include <csignal>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/ext4.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#if __has_include(<linux/f2fs.h>)
#include <linux/f2fs.h>
#define DEFRAG_HAVE_F2FS_H 1
#endif
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <sys/wait.h>

namespace fs = std::filesystem;
extern char** environ;
#include "defrag_core.h"

#ifndef JFS_SUPER_MAGIC
#define JFS_SUPER_MAGIC 0x3153464a
#endif

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

namespace DefragCore {
namespace {
bool g_verbose = false;
} // namespace

void set_verbose(bool verbose) { g_verbose = verbose; }
bool verbose_enabled() { return g_verbose; }
void log_error(const std::string& message) { std::cerr << "defrag: error: " << message << '\n'; }
void log_warning(const std::string& message) { std::cerr << "defrag: warning: " << message << '\n'; }
void log_info(const std::string& message) {
    if (g_verbose) std::cerr << "defrag: " << message << '\n';
}

namespace {
Result make_result(Status status, const char* handler, std::string message, int err = 0) {
    Result r; r.status = status; r.handler = handler; r.message = std::move(message);
    r.error_number = err; return r;
}
} // namespace

class FileDescriptor {
public:
    explicit FileDescriptor(int fd = -1) : fd_(fd) {}
    ~FileDescriptor() { if (fd_ >= 0) close(fd_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    int get() const { return fd_; }
    int release() { int fd = fd_; fd_ = -1; return fd; }
private:
    int fd_;
};


// --- Filesystem detection and policy (P1) ---------------------------------
// Magics not in every kernel header version; values from linux/magic.h.
#ifndef F2FS_SUPER_MAGIC
#define F2FS_SUPER_MAGIC 0xF2F52010
#endif
#ifndef EXFAT_SUPER_MAGIC
#define EXFAT_SUPER_MAGIC 0x2011BAB0
#endif
#ifndef OVERLAYFS_SUPER_MAGIC
#define OVERLAYFS_SUPER_MAGIC 0x794c7630
#endif
#ifndef TMPFS_MAGIC
#define TMPFS_MAGIC 0x01021994
#endif
#ifndef RAMFS_MAGIC
#define RAMFS_MAGIC 0x858458f6
#endif
#ifndef NFS_SUPER_MAGIC
#define NFS_SUPER_MAGIC 0x6969
#endif
#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC 0x65735546
#endif
#ifndef EROFS_SUPER_MAGIC_V1
#define EROFS_SUPER_MAGIC_V1 0xE0F5E1E2
#endif
#ifndef SQUASHFS_MAGIC
#define SQUASHFS_MAGIC 0x73717368
#endif
#ifndef REISERFS_SUPER_MAGIC
#define REISERFS_SUPER_MAGIC 0x52654973
#endif
#ifndef NILFS_SUPER_MAGIC
#define NILFS_SUPER_MAGIC 0x3434
#endif
#ifndef OCFS2_SUPER_MAGIC
#define OCFS2_SUPER_MAGIC 0x7461636f
#endif
#ifndef CEPH_SUPER_MAGIC
#define CEPH_SUPER_MAGIC 0x00c36400
#endif
#ifndef CIFS_SUPER_MAGIC
#define CIFS_SUPER_MAGIC 0xFF534D42
#endif
#ifndef CRAMFS_MAGIC
#define CRAMFS_MAGIC 0x28cd3d45
#endif
constexpr long kNtfsMagic = 0x5346544e;  // "NTFS"; ntfs-3g reports FUSE instead

std::string fs_name_for_magic(long type) {
    switch (type) {
        case EXT4_SUPER_MAGIC: return "Ext2/3/4";
        case BTRFS_SUPER_MAGIC: return "Btrfs";
        case XFS_SUPER_MAGIC: return "XFS";
        case F2FS_SUPER_MAGIC: return "F2FS";
        case JFS_SUPER_MAGIC: return "JFS";
        case MSDOS_SUPER_MAGIC: return "FAT16/32";
        case EXFAT_SUPER_MAGIC: return "exFAT";
        case kNtfsMagic: return "NTFS";
        case OVERLAYFS_SUPER_MAGIC: return "overlayfs";
        case TMPFS_MAGIC: return "tmpfs";
        case RAMFS_MAGIC: return "ramfs";
        case NFS_SUPER_MAGIC: return "NFS";
        case FUSE_SUPER_MAGIC: return "FUSE";
        case EROFS_SUPER_MAGIC_V1: return "EROFS";
        case SQUASHFS_MAGIC: return "squashfs";
        case CRAMFS_MAGIC: return "cramfs";
        case REISERFS_SUPER_MAGIC: return "ReiserFS";
        case NILFS_SUPER_MAGIC: return "NILFS2";
        case OCFS2_SUPER_MAGIC: return "OCFS2";
        case CEPH_SUPER_MAGIC: return "CephFS";
        case CIFS_SUPER_MAGIC: return "CIFS/SMB";
        default: return "Unknown";
    }
}

Policy policy_for_magic(long type) {
    switch (type) {
        case EXT4_SUPER_MAGIC:
        case BTRFS_SUPER_MAGIC:
        case XFS_SUPER_MAGIC:
        case F2FS_SUPER_MAGIC:
            return Policy::Native;
        // No native per-file mechanism on Linux; best-effort copy only,
        // with an explicit warning (metadata may not round-trip).
        case JFS_SUPER_MAGIC:
        case MSDOS_SUPER_MAGIC:
        case EXFAT_SUPER_MAGIC:
        case kNtfsMagic:
        case REISERFS_SUPER_MAGIC:
        case NILFS_SUPER_MAGIC:
        case OCFS2_SUPER_MAGIC:
        case CEPH_SUPER_MAGIC:
        case CIFS_SUPER_MAGIC:
            return Policy::GenericWarn;
        // Meaningless (memory filesystems), stacked/network layouts owned
        // elsewhere, or read-only by design: refuse rather than copy.
        case OVERLAYFS_SUPER_MAGIC:
        case TMPFS_MAGIC:
        case RAMFS_MAGIC:
        case NFS_SUPER_MAGIC:
        case FUSE_SUPER_MAGIC:
        case EROFS_SUPER_MAGIC_V1:
        case SQUASHFS_MAGIC:
        case CRAMFS_MAGIC:
            return Policy::Refuse;
        default:
            return Policy::Refuse;  // unrecognised: never silently copy
    }
}

namespace {
std::string policy_note(long type, Policy policy) {
    switch (policy) {
        case Policy::Native: return "filesystem-native per-file handler";
        case Policy::GenericWarn:
            return "no native per-file defragmentation mechanism on Linux; "
                   "best-effort copy-and-rename only (no contiguity guarantee, "
                   "inode changes, metadata may not round-trip)";
        case Policy::Refuse:
            if (type == TMPFS_MAGIC || type == RAMFS_MAGIC)
                return "memory filesystem: there are no disk extents to defragment";
            if (type == EROFS_SUPER_MAGIC_V1 || type == SQUASHFS_MAGIC || type == CRAMFS_MAGIC)
                return "read-only filesystem by design";
            if (type == OVERLAYFS_SUPER_MAGIC)
                return "stacked filesystem: layout belongs to the upper layer, "
                       "which statfs on the overlay path does not identify";
            if (type == NFS_SUPER_MAGIC || type == FUSE_SUPER_MAGIC)
                return "layout is owned by the server/daemon; a local copy is "
                       "not defragmentation";
            return "unrecognised filesystem; refusing rather than guessing "
                   "(--allow-generic-fallback overrides)";
    }
    return {};
}
} // namespace

FsInfo detect_filesystem(const fs::path& path) {
    FsInfo info;
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return info;
    // Cache keyed by st_dev (P1), not by parent-path string: bind mounts and
    // mount points inside a directory can no longer return a stale type for
    // a different filesystem. Only type/name/policy are cached; read-only
    // state and block size are read fresh so a remount is visible.
    static std::unordered_map<dev_t, FsInfo> cache;
    static std::mutex cache_mutex;
    struct statfs sfs {};
    if (statfs(path.c_str(), &sfs) != 0) return info;
    info.detection_ok = true;
    info.type = static_cast<long>(sfs.f_type);
    info.read_only = (sfs.f_flags & ST_RDONLY) != 0;
    info.block_size = sfs.f_bsize > 0 ? static_cast<std::uint64_t>(sfs.f_bsize) : 4096;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        const auto found = cache.find(st.st_dev);
        if (found != cache.end() && found->second.type == info.type) {
            info.name = found->second.name;
            info.policy = found->second.policy;
            info.note = found->second.note;
            return info;
        }
    }
    info.name = fs_name_for_magic(info.type);
    info.policy = policy_for_magic(info.type);
    info.note = policy_note(info.type, info.policy);
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        cache[st.st_dev] = info;
    }
    return info;
}

long get_fs_type(const fs::path& path) {
    const FsInfo info = detect_filesystem(path);
    return info.detection_ok ? info.type : 0;
}
std::string get_fs_name(long type) { return fs_name_for_magic(type); }


// --- Storage-media detection (SSD / NVMe / rotational) -------------------
// Resolves the block device backing a path (st_dev -> /sys/dev/block),
// maps a partition to its parent disk, reads queue/rotational, and walks
// dm/md "slaves" so LVM/RAID/LUKS stacks are classified by their real
// underlying devices rather than the virtual device on top. NVMe is
// identified by device name (nvme<N>n<M>[p<P>]) and/or the sysfs device
// path/transport; eMMC/SD flash (mmcblk*) counts as solid-state. Anything
// sysfs cannot answer stays Unknown: no guessing from filesystem type.
namespace {
std::string read_trimmed(const fs::path& file) {
    std::ifstream in(file);
    std::string value;
    if (!in || !(in >> value)) return {};
    return value;
}

bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

// nvme0n1 / nvme0n1p2, but not the controller-only nvme0 or a namespace
// partition of a different shape.
bool is_nvme_name(const std::string& name) {
    if (!starts_with(name, "nvme")) return false;
    size_t i = 4;
    if (i >= name.size() || !std::isdigit(static_cast<unsigned char>(name[i]))) return false;
    while (i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]))) ++i;
    if (i >= name.size() || name[i] != 'n') return false;
    ++i;
    return i < name.size() && std::isdigit(static_cast<unsigned char>(name[i]));
}

bool is_virtual_name(const std::string& name) {
    return starts_with(name, "loop") || starts_with(name, "ram") ||
           starts_with(name, "zram") || starts_with(name, "nbd");
}

struct StorageAccum {
    bool any_rotational = false;
    bool any_solid = false;
    bool any_nvme = false;
    bool any_virtual = false;
    bool any_known = false;
};

void classify_block_device(const fs::path& sysfs_root, const std::string& name,
                           int depth, std::set<std::string>& visited,
                           StorageInfo& info, StorageAccum& accum) {
    if (name.empty() || depth > 8 || !visited.insert(name).second) return;
    std::error_code ec;
    // Prefer /sys/class/block/<name> (stable name); fall back to the
    // canonical dev/block target's directory.
    // Real sysfs exposes both /sys/class/block/<name> and the legacy
    // /sys/block/<name> symlink; accept either.
    fs::path dir = sysfs_root / "class" / "block" / name;
    if (!fs::exists(dir, ec)) {
        ec.clear();
        dir = sysfs_root / "block" / name;
        if (!fs::exists(dir, ec)) return;
    }
    const fs::path canonical = fs::canonical(dir, ec);
    const fs::path real_dir = ec ? dir : canonical;

    // Partition -> parent disk: sysfs marks partitions with a "partition"
    // file and nests them under the disk directory.
    std::string disk = name;
    fs::path disk_dir = real_dir;
    if (fs::exists(real_dir / "partition", ec)) {
        const fs::path parent = real_dir.parent_path();
        if (!parent.filename().empty()) {
            disk = parent.filename().string();
            disk_dir = parent;
        }
    }
    if (info.device.empty()) {
        info.device = name;
        info.disk = disk;
    } else {
        info.underlying_devices.push_back(name);
    }

    // Transport: explicit sysfs attribute where present, else subsystem /
    // path evidence. Only recorded, never invented.
    if (info.transport.empty()) {
        std::string transport = read_trimmed(disk_dir / "device" / "transport");
        if (transport.empty()) transport = read_trimmed(real_dir / "device" / "transport");
        if (!transport.empty()) info.transport = transport;
    }

    const bool nvme = is_nvme_name(disk) || is_nvme_name(name) ||
                      real_dir.string().find("/nvme/") != std::string::npos ||
                      info.transport == "nvme";
    if (nvme) {
        accum.any_nvme = true;
        accum.any_solid = true;
        accum.any_known = true;
        if (info.transport.empty()) info.transport = "nvme";
    }
    if (is_virtual_name(disk)) {
        accum.any_virtual = true;
        accum.any_known = true;
    }
    if (starts_with(disk, "pmem")) {  // persistent memory
        accum.any_solid = true;
        accum.any_known = true;
        if (info.transport.empty()) info.transport = "pmem";
    }
    if (starts_with(disk, "mmcblk")) {  // eMMC / SD flash
        accum.any_solid = true;
        accum.any_known = true;
        if (info.transport.empty()) info.transport = "mmc";
    }

    // dm/md slaves: classify the real devices underneath instead of
    // trusting the virtual device's own rotational flag.
    const fs::path slaves = real_dir / "slaves";
    bool had_slaves = false;
    if (fs::is_directory(slaves, ec)) {
        for (const auto& entry : fs::directory_iterator(slaves, ec)) {
            had_slaves = true;
            classify_block_device(sysfs_root, entry.path().filename().string(),
                                  depth + 1, visited, info, accum);
        }
    }
    if (had_slaves) return;

    const std::string rotational = read_trimmed(disk_dir / "queue" / "rotational");
    if (rotational == "1") {
        accum.any_rotational = true;
        accum.any_known = true;
    } else if (rotational == "0" && !is_virtual_name(disk)) {
        accum.any_solid = true;
        accum.any_known = true;
    }
}
}  // namespace

std::string storage_kind_name(StorageKind kind) {
    switch (kind) {
        case StorageKind::Rotational: return "rotational";
        case StorageKind::Ssd: return "ssd";
        case StorageKind::Nvme: return "nvme";
        case StorageKind::Mixed: return "mixed";
        case StorageKind::Virtual: return "virtual";
        case StorageKind::Unknown: return "unknown";
    }
    return "unknown";
}

StorageInfo detect_storage_for_device(unsigned major_number, unsigned minor_number,
                                      const fs::path& sysfs_root) {
    StorageInfo info;
    const fs::path entry = sysfs_root / "dev" / "block" /
        (std::to_string(major_number) + ":" + std::to_string(minor_number));
    std::error_code ec;
    const fs::path canonical = fs::canonical(entry, ec);
    if (ec || canonical.filename().empty()) {
        info.note = "no sysfs block device for this filesystem "
                    "(memory/network/stacked filesystem, or anonymous device)";
        return info;
    }
    StorageAccum accum;
    std::set<std::string> visited;
    classify_block_device(sysfs_root, canonical.filename().string(), 0,
                          visited, info, accum);
    if (info.device.empty()) {
        info.note = "block device not present under sysfs class/block";
        return info;
    }
    info.detection_ok = accum.any_known;
    info.is_nvme = accum.any_nvme;
    info.is_solid_state = accum.any_solid;
    if (accum.any_rotational && accum.any_solid) {
        info.kind = StorageKind::Mixed;
        info.rotational = -1;
        info.note = "underlying devices mix rotational and solid-state media";
    } else if (accum.any_nvme) {
        info.kind = StorageKind::Nvme;
        info.rotational = 0;
        info.note = "NVMe solid-state device";
    } else if (accum.any_solid) {
        info.kind = StorageKind::Ssd;
        info.rotational = 0;
        info.note = "solid-state/flash device (queue/rotational=0)";
    } else if (accum.any_rotational) {
        info.kind = StorageKind::Rotational;
        info.rotational = 1;
        info.note = "rotational device (queue/rotational=1)";
    } else if (accum.any_virtual) {
        info.kind = StorageKind::Virtual;
        info.note = "virtual block device; backing media not visible in sysfs";
    } else {
        info.note = "sysfs exposes no rotational/transport data for this device";
    }
    if (!info.underlying_devices.empty())
        info.note += "; classified via underlying device(s) (dm/LVM/RAID slaves)";
    return info;
}

StorageInfo detect_storage(const fs::path& path, const fs::path& sysfs_root,
                           const fs::path& mounts_path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
        StorageInfo info;
        info.note = "cannot stat path";
        return info;
    }
    StorageInfo info = detect_storage_for_device(
        static_cast<unsigned>(major(st.st_dev)),
        static_cast<unsigned>(minor(st.st_dev)), sysfs_root);
    if (!info.device.empty()) return info;
    // Fallback: some filesystems (btrfs) report an anonymous st_dev with no
    // sysfs block entry. Resolve the mount source from /proc/mounts by
    // longest mountpoint prefix and classify that device instead. For a
    // multi-device btrfs this names one member device; slaves walking in
    // classify_block_device still applies when it is a dm/md stack.
    std::error_code ec;
    fs::path absolute = fs::absolute(path, ec);
    if (ec) return info;
    absolute = absolute.lexically_normal();
    std::ifstream mounts(mounts_path);
    std::string source, mountpoint, rest;
    std::string best_source;
    size_t best_len = 0;
    while (mounts >> source >> mountpoint) {
        std::getline(mounts, rest);
        // /proc/mounts octal-escapes space/tab/newline/backslash.
        std::string unescaped;
        for (size_t i = 0; i < mountpoint.size(); ++i) {
            if (mountpoint[i] == '\\' && i + 3 < mountpoint.size() &&
                mountpoint[i + 1] >= '0' && mountpoint[i + 1] <= '7') {
                unescaped += static_cast<char>(
                    (mountpoint[i + 1] - '0') * 64 + (mountpoint[i + 2] - '0') * 8 +
                    (mountpoint[i + 3] - '0'));
                i += 3;
            } else {
                unescaped += mountpoint[i];
            }
        }
        const std::string target = absolute.string();
        const bool prefix = target == unescaped ||
            (target.rfind(unescaped, 0) == 0 &&
             (unescaped == "/" || target[unescaped.size()] == '/'));
        if (prefix && unescaped.size() >= best_len &&
            source.rfind("/dev/", 0) == 0) {
            best_len = unescaped.size();
            best_source = source;
        }
    }
    if (best_source.empty()) return info;
    // /dev may be unpopulated (containers): resolve by sysfs name instead.
    // /dev/mapper/<name> matches /sys/class/block/dm-*/dm/name; a plain
    // /dev/<name> matches the class/block entry directly.
    {
        std::string candidate;
        const std::string base = fs::path(best_source).filename().string();
        std::error_code name_ec;
        if (fs::exists(sysfs_root / "class" / "block" / base, name_ec) ||
            fs::exists(sysfs_root / "block" / base, name_ec)) {
            candidate = base;
        } else {
            for (const fs::path& class_block :
                 {sysfs_root / "class" / "block", sysfs_root / "block"}) {
                if (!candidate.empty()) break;
                name_ec.clear();
                for (const auto& entry : fs::directory_iterator(class_block, name_ec)) {
                    if (read_trimmed(entry.path() / "dm" / "name") == base) {
                        candidate = entry.path().filename().string();
                        break;
                    }
                }
            }
        }
        if (!candidate.empty()) {
            StorageInfo named;
            StorageAccum accum;
            std::set<std::string> visited;
            classify_block_device(sysfs_root, candidate, 0, visited, named, accum);
            if (!named.device.empty()) {
                named.detection_ok = accum.any_known;
                named.is_nvme = accum.any_nvme;
                named.is_solid_state = accum.any_solid;
                if (accum.any_rotational && accum.any_solid) {
                    named.kind = StorageKind::Mixed; named.rotational = -1;
                    named.note = "underlying devices mix rotational and solid-state media";
                } else if (accum.any_nvme) {
                    named.kind = StorageKind::Nvme; named.rotational = 0;
                    named.note = "NVMe solid-state device";
                } else if (accum.any_solid) {
                    named.kind = StorageKind::Ssd; named.rotational = 0;
                    named.note = "solid-state/flash device (queue/rotational=0)";
                } else if (accum.any_rotational) {
                    named.kind = StorageKind::Rotational; named.rotational = 1;
                    named.note = "rotational device (queue/rotational=1)";
                } else if (accum.any_virtual) {
                    named.kind = StorageKind::Virtual;
                    named.note = "virtual block device; backing media not visible in sysfs";
                } else {
                    named.note = "sysfs exposes no rotational/transport data for this device";
                }
                named.note += "; resolved via mount source " + best_source;
                return named;
            }
        }
    }
    struct stat dev_st {};
    if (stat(best_source.c_str(), &dev_st) != 0 || !S_ISBLK(dev_st.st_mode))
        return info;
    StorageInfo from_mount = detect_storage_for_device(
        static_cast<unsigned>(major(dev_st.st_rdev)),
        static_cast<unsigned>(minor(dev_st.st_rdev)), sysfs_root);
    if (!from_mount.device.empty()) {
        from_mount.note += "; resolved via mount source " + best_source;
        return from_mount;
    }
    return info;
}

int media_rotational(const fs::path& path) {
    return detect_storage(path).rotational;
}

class Defragmenter {
public:
    virtual ~Defragmenter() = default;
    virtual Result defragment(const fs::path&, ProgressCallback, const Options&) = 0;
    // Legacy bool convenience used by older tests/callers.
    bool defragment(const fs::path& path, ProgressCallback callback) {
        return defragment(path, callback, Options{}).succeeded();
    }
};

// Temporary files are created as "." + filename + suffix + "XXXXXX" beside
// the source. Refuse up front when that name would exceed NAME_MAX instead
// of failing later inside mkstemp with a cryptic error.
// suffix is a string_view so its length is bounded by construction; no
// strlen is ever run over a possibly unterminated pointer (cpp:S5813).
static bool temp_pattern_fits(const std::string& filename, std::string_view suffix) {
    const size_t needed = 1 + filename.size() + suffix.size() + 6;
    return needed <= static_cast<size_t>(NAME_MAX);
}

static bool copy_xattrs(int source_fd, int destination_fd) {
    // The xattr list can grow between the size query and the read; if the
    // second call reports more bytes than the buffer holds, re-read with a
    // larger buffer instead of parsing a truncated list.
    for (int attempt = 0; attempt < 3; ++attempt) {
        const ssize_t size = flistxattr(source_fd, nullptr, 0);
        if (size < 0) return false;
        if (size == 0) return true;
        std::vector<char> names(static_cast<size_t>(size));
        const ssize_t actual = flistxattr(source_fd, names.data(), names.size());
        if (actual < 0) return false;
        if (static_cast<size_t>(actual) > names.size()) continue;

        // Parse names with memchr bounded by the returned length; never
        // strlen past the end of the buffer.
        size_t offset = 0;
        while (offset < static_cast<size_t>(actual)) {
            const char* start = names.data() + offset;
            const size_t remaining = static_cast<size_t>(actual) - offset;
            const void* terminator = std::memchr(start, '\0', remaining);
            if (terminator == nullptr) {
                errno = EIO;
                return false;
            }
            const char* end = static_cast<const char*>(terminator);
            if (end == start) {
                errno = EIO;
                return false;
            }
            const std::string name(start, end);
            const ssize_t value_size = fgetxattr(source_fd, name.c_str(), nullptr, 0);
            if (value_size < 0) return false;
            std::vector<char> value(static_cast<size_t>(value_size));
            if (value_size > 0 && fgetxattr(source_fd, name.c_str(), value.data(), value.size()) != value_size) return false;
            // An empty value still needs a valid pointer for fsetxattr.
            static const char empty_value = 0;
            const void* data = value.empty() ? static_cast<const void*>(&empty_value) : value.data();
            if (fsetxattr(destination_fd, name.c_str(), data, value.size(), 0) != 0) return false;
            offset += static_cast<size_t>(end - start) + 1;
        }
        return true;
    }
    errno = EAGAIN;
    return false;
}

// Copy one data extent [offset, offset + length) from source to destination.
// Prefers copy_file_range; falls back to pread/pwrite with the caller's 1 MiB
// buffer if the filesystem or kernel does not support it.
static bool copy_extent(int source, int destination, off_t offset, off_t length,
                        std::vector<char>& buffer, bool& use_copy_file_range) {
    off_t done = 0;
    while (done < length) {
        if (use_copy_file_range) {
            const size_t chunk = static_cast<size_t>(std::min<off_t>(length - done, 16 * 1024 * 1024));
            loff_t in_offset = offset + done;
            loff_t out_offset = offset + done;
            const ssize_t copied = copy_file_range(source, &in_offset, destination, &out_offset, chunk, 0);
            if (copied < 0) {
                if (errno == EINTR) continue;
                if (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP || errno == EXDEV ||
                    errno == EPERM || errno == EBADF) {
                    use_copy_file_range = false;
                    continue;
                }
                std::cerr << "copy_file_range failed: " << std::strerror(errno) << '\n';
                return false;
            }
            if (copied == 0) {
                std::cerr << "copy_file_range returned zero bytes unexpectedly\n";
                errno = EIO;
                return false;
            }
            done += copied;
            continue;
        }
        const size_t to_read = static_cast<size_t>(
            std::min<off_t>(length - done, static_cast<off_t>(buffer.size())));
        ssize_t count = 0;
        do {
            count = pread(source, buffer.data(), to_read, offset + done);
        } while (count < 0 && errno == EINTR);
        if (count < 0) {
            std::cerr << "Read failed: " << std::strerror(errno) << '\n';
            return false;
        }
        if (count == 0) {
            std::cerr << "Unexpected end of file while copying\n";
            errno = EIO;
            return false;
        }
        ssize_t written = 0;
        while (written < count) {
            ssize_t result = 0;
            do {
                result = pwrite(destination, buffer.data() + written,
                                static_cast<size_t>(count - written), offset + done + written);
            } while (result < 0 && errno == EINTR);
            if (result <= 0) {
                std::cerr << "Write failed: " << std::strerror(errno) << '\n';
                return false;
            }
            written += result;
        }
        done += count;
    }
    return true;
}

class GenericDefragmenter final : public Defragmenter {
public:
    using Defragmenter::defragment;
    Result defragment(const fs::path& path, ProgressCallback callback, const Options&) override {
        const bool ok = run(path, callback);
        Result r = make_result(ok ? Status::Unchanged : Status::Failed, "generic",
            ok ? "best-effort copy-and-rename completed (no contiguity guarantee; inode changed)"
               : "generic copy-and-rename failed; original left untouched",
            ok ? 0 : errno);
        r.preserves_inode = false;
        r.may_break_reflinks = true;
        return r;
    }
private:
    bool run(const fs::path& path, ProgressCallback callback) {
        // O_NOATIME avoids updating the source's atime; fall back without it
        // when the caller lacks permission to use it (EPERM).
        int source_fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NOATIME);
        if (source_fd < 0 && errno == EPERM) {
            source_fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        }
        FileDescriptor source(source_fd);
        if (source.get() < 0) {
            std::cerr << "Cannot open source safely: " << std::strerror(errno) << '\n';
            return false;
        }
        struct stat original{};
        if (fstat(source.get(), &original) != 0 || !S_ISREG(original.st_mode) || original.st_nlink != 1) {
            std::cerr << "Refusing generic replacement of non-regular or multiply-linked file: " << path << '\n';
            return false;
        }

        const std::string filename = path.filename().string();
        if (!temp_pattern_fits(filename, ".defrag-")) {
            std::cerr << "File name too long to create a temporary copy beside it "
                         "(temporary name would exceed NAME_MAX="
                      << NAME_MAX << "): " << path << '\n';
            return false;
        }
        fs::path pattern = path.parent_path() / ("." + filename + ".defrag-XXXXXX");
        std::string pattern_string = pattern.string();
        std::vector<char> writable(pattern_string.begin(), pattern_string.end());
        writable.push_back('\0');
        FileDescriptor destination(mkstemp(writable.data()));
        if (destination.get() < 0) {
            std::cerr << "Cannot create temporary file beside source: " << std::strerror(errno) << '\n';
            return false;
        }
        const fs::path temporary(writable.data());
        bool renamed = false;
        auto cleanup = [&]() { if (!renamed) unlink(temporary.c_str()); };

        // Preallocate the destination so a full disk is found before copying
        // instead of halfway through. ENOSPC fails early; filesystems that
        // do not support fallocate (EOPNOTSUPP/ENOSYS) simply continue
        // without it.
        bool preallocated = false;
        if (original.st_size > 0) {
            const int alloc_result = posix_fallocate(destination.get(), 0, original.st_size);
            if (alloc_result == ENOSPC) {
                std::cerr << "Not enough free space to copy " << path << " (needs "
                          << original.st_size << " bytes): " << std::strerror(alloc_result) << '\n';
                cleanup();
                return false;
            }
            if (alloc_result == 0) {
                preallocated = true;
            } else if (alloc_result != EOPNOTSUPP && alloc_result != ENOSYS) {
                log_warning(std::string("Could not preallocate temporary file for ") + path.string() +
                            ": " + std::strerror(alloc_result) + "; copying without preallocation.");
            }
        }

        std::vector<char> buffer(1024 * 1024);
        // Deliberately no copy_file_range: on reflink-capable filesystems it may
        // share the original fragmented extents, making the "copy" a no-op
        // layout-wise. A real read/write copy allocates fresh extents.
        bool use_copy_file_range = false;
        bool sparse_supported = true;
        off_t pos = 0;
        int last_reported = -1;
        auto report_progress = [&]() {
            if (!callback) return;
            const int percent = original.st_size == 0 ? 100
                : static_cast<int>((pos * 100) / original.st_size);
            if (percent != last_reported) {
                callback(std::min(percent, 100), 100, filename);
                last_reported = percent;
            }
        };
        while (pos < original.st_size) {
            off_t data_start = pos;
            off_t hole_start = original.st_size;
            if (sparse_supported) {
                const off_t found = lseek(source.get(), pos, SEEK_DATA);
                if (found < 0) {
                    if (errno == ENXIO) break;  // The rest of the file is a hole.
                    if (errno == EINVAL) {
                        sparse_supported = false;  // Filesystem lacks SEEK_DATA/SEEK_HOLE.
                    } else {
                        std::cerr << "Failed to locate file data: " << std::strerror(errno) << '\n';
                        cleanup();
                        return false;
                    }
                } else {
                    data_start = found;
                    const off_t hole = lseek(source.get(), data_start, SEEK_HOLE);
                    if (hole < 0) {
                        if (errno == EINVAL) {
                            sparse_supported = false;
                        } else {
                            std::cerr << "Failed to locate file hole: " << std::strerror(errno) << '\n';
                            cleanup();
                            return false;
                        }
                    } else {
                        hole_start = hole;
                    }
                }
            }
            if (data_start > pos) {
                // Skip the hole: punch it out of the preallocated destination
                // so it stays sparse, and seek past it in either case.
                if (preallocated &&
                    fallocate(destination.get(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                              pos, data_start - pos) != 0) {
                    log_warning(std::string("Could not punch hole in temporary file for ") + path.string() +
                                ": " + std::strerror(errno) + "; hole will be written as zeroes.");
                }
                if (lseek(destination.get(), data_start, SEEK_SET) < 0) {
                    std::cerr << "Failed to seek in temporary file: " << std::strerror(errno) << '\n';
                    cleanup();
                    return false;
                }
            }
            if (!copy_extent(source.get(), destination.get(), data_start, hole_start - data_start,
                             buffer, use_copy_file_range)) {
                cleanup();
                return false;
            }
            pos = hole_start;
            report_progress();
        }
        // A trailing hole (or a fully sparse file) leaves the destination
        // short; restore the exact size without writing zeroes.
        if (ftruncate(destination.get(), original.st_size) != 0) {
            std::cerr << "Failed to set temporary file size: " << std::strerror(errno) << '\n';
            cleanup();
            return false;
        }

        struct stat after_copy{};
        if (fstat(source.get(), &after_copy) != 0 || original.st_dev != after_copy.st_dev || original.st_ino != after_copy.st_ino ||
            original.st_size != after_copy.st_size || original.st_mtim.tv_sec != after_copy.st_mtim.tv_sec ||
            original.st_mtim.tv_nsec != after_copy.st_mtim.tv_nsec) {
            // ctime is deliberately not compared: reading the source can
            // update atime (where O_NOATIME is not honoured), which moves
            // ctime without any content change. Size+mtime+identity is
            // the content-change signal.
            std::cerr << "Source changed while it was being copied; leaving original untouched."
                          << " size " << original.st_size << "->" << after_copy.st_size
                          << " mtime " << original.st_mtim.tv_sec << '.' << original.st_mtim.tv_nsec
                          << "->" << after_copy.st_mtim.tv_sec << '.' << after_copy.st_mtim.tv_nsec
                          << " ctime " << original.st_ctim.tv_sec << '.' << original.st_ctim.tv_nsec
                          << "->" << after_copy.st_ctim.tv_sec << '.' << after_copy.st_ctim.tv_nsec << "\n";
            cleanup();
            return false;
        }
        struct stat dest_stat {};
        const bool ownership_matches = fstat(destination.get(), &dest_stat) == 0 &&
            dest_stat.st_uid == original.st_uid && dest_stat.st_gid == original.st_gid;
        if ((!ownership_matches &&
             fchown(destination.get(), original.st_uid, original.st_gid) != 0) ||
            fchmod(destination.get(), original.st_mode & 07777) != 0) {
            std::cerr << "Unable to preserve ownership or permissions: " << std::strerror(errno) << '\n';
            cleanup();
            return false;
        }
        if (!copy_xattrs(source.get(), destination.get())) {
            std::cerr << "Unable to preserve extended attributes: " << std::strerror(errno) << '\n';
            cleanup();
            return false;
        }
        struct timespec times[2] = {original.st_atim, original.st_mtim};
        if (futimens(destination.get(), times) != 0 || fsync(destination.get()) != 0) {
            std::cerr << "Unable to finalize temporary file: " << std::strerror(errno) << '\n';
            cleanup();
            return false;
        }

        struct stat current_path{};
        if (lstat(path.c_str(), &current_path) != 0 || current_path.st_dev != original.st_dev || current_path.st_ino != original.st_ino ||
            !S_ISREG(current_path.st_mode) || current_path.st_nlink != 1) {
            std::cerr << "Source path changed during copy; refusing replacement.\n";
            cleanup();
            return false;
        }
        if (rename(temporary.c_str(), path.c_str()) != 0) {
            std::cerr << "Atomic replacement failed: " << std::strerror(errno) << '\n';
            cleanup();
            return false;
        }
        renamed = true;
        const fs::path parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
        FileDescriptor directory(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (directory.get() < 0 || fsync(directory.get()) != 0) {
            // The rename already happened and the file is durable; a failed
            // directory sync is a warning, not a failure of the defrag.
            log_warning(std::string("Replacement completed but directory sync failed for ") +
                        parent.string() + ": " + std::strerror(errno));
        }
        if (callback) callback(100, 100, filename);
        return true;
    }
};

// --- Extent collection / analysis reduction (P1) ---------------------------
namespace {
// Page FIEMAP over an open fd. Returns false when FIEMAP is unsupported
// (EOPNOTSUPP/ENOSYS/EINVAL) so callers can use the SEEK_DATA fallback.
bool collect_extents(int fd, std::vector<ExtentInfo>& out) {
    constexpr std::uint32_t max_extents = 512;
    std::vector<char> buffer(sizeof(struct fiemap) + max_extents * sizeof(struct fiemap_extent));
    struct fiemap* fm = reinterpret_cast<struct fiemap*>(buffer.data());
    std::uint64_t start = 0;
    while (true) {
        std::memset(fm, 0, buffer.size());
        fm->fm_start = start;
        fm->fm_length = UINT64_MAX;
        fm->fm_flags = FIEMAP_FLAG_SYNC;
        fm->fm_extent_count = max_extents;
        if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0) return false;
        if (fm->fm_mapped_extents == 0) return true;
        bool last_seen = false;
        for (std::uint32_t i = 0; i < fm->fm_mapped_extents; ++i) {
            const struct fiemap_extent& e = fm->fm_extents[i];
            out.push_back(ExtentInfo{e.fe_logical, e.fe_physical, e.fe_length, e.fe_flags});
            if ((e.fe_flags & FIEMAP_EXTENT_LAST) != 0) last_seen = true;
        }
        if (last_seen || fm->fm_mapped_extents < max_extents) return true;
        const ExtentInfo& last = out.back();
        start = last.logical + last.length;
    }
}
} // namespace

Analysis reduce_extents(const std::vector<ExtentInfo>& extents,
                        std::uint64_t file_size, std::uint64_t block_size) {
    Analysis a;
    a.ok = true;
    a.file_size = file_size;
    a.raw_extent_count = extents.size();
    if (block_size == 0) block_size = 4096;
    // Ideal: ext4's maximum extent is 128 MiB at 4 KiB blocks; using that as
    // the target extent size keeps ideally-laid-out large files from being
    // reported fragmented merely for exceeding one extent-tree entry.
    constexpr std::uint64_t kTargetExtentBytes = 128ULL * 1024 * 1024;
    a.ideal_extent_count = file_size == 0 ? 0
        : std::max<std::uint64_t>(1, (file_size + kTargetExtentBytes - 1) / kTargetExtentBytes);
    std::uint64_t merged = 0;
    for (std::size_t i = 0; i < extents.size(); ++i) {
        const ExtentInfo& e = extents[i];
        a.total_blocks += (e.length + block_size - 1) / block_size;
        if (e.flags & FIEMAP_EXTENT_SHARED) a.shared = true;
        if (e.flags & (FIEMAP_EXTENT_DATA_INLINE | FIEMAP_EXTENT_DATA_TAIL)) a.inline_data = true;
        if (e.flags & (FIEMAP_EXTENT_ENCODED | FIEMAP_EXTENT_DATA_ENCRYPTED)) a.encoded = true;
        if (e.flags & FIEMAP_EXTENT_UNWRITTEN) a.unwritten = true;
        if (e.flags & FIEMAP_EXTENT_DELALLOC) a.delalloc = true;
        if (e.flags & FIEMAP_EXTENT_NOT_ALIGNED) a.not_aligned = true;
        bool adjacent = false;
        if (i > 0) {
            const ExtentInfo& prev = extents[i - 1];
            // Physically and logically contiguous neighbours are one run on
            // disk, however the extent tree chose to split them. Unknown
            // physical locations (delalloc, physical==0) never merge.
            adjacent = prev.physical != 0 && e.physical != 0 &&
                       prev.physical + prev.length == e.physical &&
                       prev.logical + prev.length == e.logical;
        }
        if (!adjacent) ++merged;
    }
    a.extent_count = merged;
    a.fragmented = merged > a.ideal_extent_count;
    a.fragmentation_score = a.ideal_extent_count == 0 ? 0.0
        : static_cast<double>(merged) / static_cast<double>(a.ideal_extent_count);
    return a;
}

std::uint64_t blocks_for_bytes(std::uint64_t bytes, std::uint64_t block_size) {
    if (block_size == 0) block_size = 4096;
    return (bytes + block_size - 1) / block_size;
}

std::vector<MoveChunk> plan_ext4_moves(std::uint64_t total_blocks,
                                       std::uint64_t max_chunk_blocks) {
    std::vector<MoveChunk> chunks;
    if (max_chunk_blocks == 0) max_chunk_blocks = 32768;
    for (std::uint64_t done = 0; done < total_blocks;) {
        const std::uint64_t len = std::min(max_chunk_blocks, total_blocks - done);
        chunks.push_back(MoveChunk{done, done, len});
        done += len;
    }
    return chunks;
}

class Ext4Defragmenter final : public Defragmenter {
public:
    using Defragmenter::defragment;
    Result defragment(const fs::path& path, ProgressCallback callback, const Options&) override {
        auto fail = [](const std::string& msg, int err) {
            log_error(msg);
            Result r = make_result(Status::Failed, "ext4", msg, err);
            r.preserves_inode = true;
            return r;
        };
        FileDescriptor file(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0)
            return fail("Cannot open file for ext4 defragmentation: " + path.string() +
                        ": " + std::strerror(errno), errno);
        struct stat st {};
        if (fstat(file.get(), &st) != 0)
            return fail("Cannot stat file for ext4 defragmentation: " + path.string() +
                        ": " + std::strerror(errno), errno);
        if (!S_ISREG(st.st_mode) || st.st_size == 0)
            return fail("Ext4 defragmentation requires a non-empty regular file: " + path.string(), EINVAL);
        const FsInfo info = detect_filesystem(path);
        const std::uint64_t block_size = info.block_size;
        const std::string filename = path.filename().string();
        if (!temp_pattern_fits(filename, ".donor-"))
            return fail("File name too long to create an ext4 donor file beside it: " + path.string(), ENAMETOOLONG);
        fs::path donor_path = path.parent_path() / ("." + filename + ".donor-XXXXXX");
        std::string pattern(donor_path.string());
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        FileDescriptor donor(mkstemp(writable.data()));
        if (donor.get() < 0)
            return fail("Cannot create ext4 donor file beside source: " + path.string() +
                        ": " + std::strerror(errno), errno);
        const fs::path donor_name(writable.data());
        // Unlink immediately (e4defrag procedure): the donor exists only as
        // an open fd, so a crash cannot leave a stray visible file behind.
        unlink(donor_name.c_str());
        const int alloc_result = posix_fallocate(donor.get(), 0, st.st_size);
        if (alloc_result != 0)
            return fail("Cannot allocate ext4 donor file for " + path.string() + " (needs " +
                        std::to_string(st.st_size) + " bytes): " + std::strerror(alloc_result),
                        alloc_result);
        // P0 donor check: only move if the donor layout actually improves
        // on the target. fallocate success alone guarantees nothing.
        std::vector<ExtentInfo> target_extents, donor_extents;
        const bool have_target = collect_extents(file.get(), target_extents);
        const bool have_donor = collect_extents(donor.get(), donor_extents);
        if (have_target && have_donor) {
            const Analysis target = reduce_extents(target_extents,
                static_cast<std::uint64_t>(st.st_size), block_size);
            const Analysis donor_a = reduce_extents(donor_extents,
                static_cast<std::uint64_t>(st.st_size), block_size);
            if (donor_a.extent_count >= target.extent_count) {
                Result r = make_result(Status::Unchanged, "ext4",
                    "donor layout (" + std::to_string(donor_a.extent_count) +
                    " extents) does not improve on target (" +
                    std::to_string(target.extent_count) +
                    " extents); free space is too fragmented, nothing moved");
                r.preserves_inode = true;
                return r;
            }
        }
        // P0 units fix: move_extent orig_start/donor_start/len/moved_len are
        // in filesystem BLOCKS (linux/ext4.h), not bytes. Move in chunks of
        // at most 32768 blocks and honour moved_len for partial moves.
        const std::uint64_t total_blocks =
            blocks_for_bytes(static_cast<std::uint64_t>(st.st_size), block_size);
        for (const MoveChunk& chunk : plan_ext4_moves(total_blocks, 32768)) {
            std::uint64_t done = 0;
            while (done < chunk.len) {
                move_extent request {};
                request.donor_fd = static_cast<__u32>(donor.get());
                request.orig_start = chunk.orig_start + done;
                request.donor_start = chunk.donor_start + done;
                request.len = chunk.len - done;
                if (ioctl(file.get(), EXT4_IOC_MOVE_EXT, &request) != 0) {
                    const int err = errno;
                    return fail("Ext4 extent move failed for " + path.string() + " at block " +
                                std::to_string(request.orig_start) + ": " + std::strerror(err) +
                                (err == EOPNOTSUPP
                                     ? " (ext2/ext3 and fscrypt-encrypted files do not support MOVE_EXT)"
                                     : ""), err);
                }
                if (request.moved_len == 0)
                    return fail("Ext4 extent move made no progress for " + path.string() +
                                " at block " + std::to_string(request.orig_start), EIO);
                done += request.moved_len;
            }
            if (callback && total_blocks > 0)
                callback(static_cast<int>((chunk.orig_start + chunk.len) * 100 / total_blocks),
                         100, filename);
        }
        if (callback) callback(100, 100, filename);
        Result r = make_result(Status::Unchanged, "ext4", "ext4 extent move completed");
        r.preserves_inode = true;
        return r;
    }
};

class BtrfsDefragmenter final : public Defragmenter {
public:
    using Defragmenter::defragment;
    Result defragment(const fs::path& path, ProgressCallback callback, const Options&) override {
        FileDescriptor file(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0) {
            const int err = errno;
            log_error("Cannot open file for btrfs defragmentation: " + path.string() +
                      ": " + std::strerror(err));
            Result r = make_result(Status::Failed, "btrfs",
                "cannot open file for btrfs defragmentation: " + std::string(std::strerror(err)), err);
            r.preserves_inode = true; r.may_break_reflinks = true;
            return r;
        }
        // Btrfs defragmentation rewrites extents and breaks reflink/snapshot
        // sharing, increasing space usage. Say so before doing it.
        log_warning("Btrfs defragmentation of " + path.string() +
                    " will break reflink/snapshot sharing of its extents and may increase space usage.");
        btrfs_ioctl_defrag_range_args args {};
        args.start = 0;
        args.len = UINT64_MAX;
        args.flags = BTRFS_DEFRAG_RANGE_START_IO;
        args.extent_thresh = 256 * 1024;  // kernel default target, made explicit
        if (ioctl(file.get(), BTRFS_IOC_DEFRAG_RANGE, &args) != 0) {
            const int err = errno;
            log_error("Btrfs defragmentation failed for " + path.string() +
                      ": " + std::strerror(err));
            Result r = make_result(Status::Failed, "btrfs",
                "btrfs defragmentation failed: " + std::string(std::strerror(err)), err);
            r.preserves_inode = true; r.may_break_reflinks = true;
            return r;
        }
        fsync(file.get());
        if (callback) callback(100, 100, path.filename().string());
        Result r = make_result(Status::Unchanged, "btrfs",
            "btrfs defragmentation completed (target extent size is advisory; reflinks broken)");
        r.preserves_inode = true; r.may_break_reflinks = true;
        return r;
    }
};

class F2fsDefragmenter final : public Defragmenter {
public:
    using Defragmenter::defragment;
    Result defragment(const fs::path& path, ProgressCallback callback, const Options&) override {
        auto fail = [](const std::string& msg, int err) {
            log_error(msg);
            Result r = make_result(Status::Failed, "f2fs", msg, err);
            r.preserves_inode = true;
            return r;
        };
#ifndef DEFRAG_HAVE_F2FS_H
        (void)path; (void)callback;
        return fail("F2FS handler unavailable: built without linux/f2fs.h", ENOSYS);
#else
        FileDescriptor file(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0)
            return fail("Cannot open file for F2FS defragmentation: " + path.string() +
                        ": " + std::strerror(errno), errno);
        struct stat st {};
        if (fstat(file.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0)
            return fail("F2FS defragmentation requires a non-empty regular file: " + path.string(), EINVAL);
        // F2FS is log-structured for flash: defragmenting rewrites blocks
        // into fresh segments and leaves holes for GC. That trades write
        // amplification for sequential-read layout; it is opt-in by virtue
        // of running this tool on the file, but the cost is stated.
        log_warning("F2FS defragmentation of " + path.string() +
                    " rewrites blocks on flash storage (write amplification); "
                    "consider whether sequential layout is worth the erase cycles.");
        f2fs_defragment range {};
        range.start = 0;
        range.len = static_cast<__u64>(st.st_size);
        if (ioctl(file.get(), F2FS_IOC_DEFRAGMENT, &range) != 0) {
            const int err = errno;
            return fail("F2FS defragmentation failed for " + path.string() + ": " +
                        std::strerror(err) +
                        (err == EPERM
                             ? " (the ioctl historically required CAP_SYS_ADMIN; "
                               "current-kernel privilege requirement is unverified)"
                             : ""), err);
        }
        if (callback) callback(100, 100, path.filename().string());
        Result r = make_result(Status::Unchanged, "f2fs", "F2FS defragmentation completed");
        r.preserves_inode = true;
        return r;
#endif
    }
};

namespace {
// Resolve xfs_fsr to an absolute path (P3 privilege model). When running
// as root, PATH is ignored entirely and only fixed system directories are
// searched, so a user-controlled PATH cannot substitute the binary. As a
// non-root user PATH is honoured (tests and per-user installs rely on it),
// but the resolved absolute path is what gets executed.
std::string resolve_xfs_fsr() {
    auto usable = [](const std::string& candidate) {
        struct stat st {};
        return stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
               access(candidate.c_str(), X_OK) == 0;
    };
    const char* fixed[] = {"/usr/sbin/xfs_fsr", "/sbin/xfs_fsr",
                           "/usr/bin/xfs_fsr", "/bin/xfs_fsr"};
    if (geteuid() == 0) {
        for (const char* candidate : fixed)
            if (usable(candidate)) return candidate;
        return {};
    }
    // Non-root: PATH first (per-user installs and tests), then fixed dirs.
    const char* path_env = std::getenv("PATH");
    if (path_env) {
        std::string rest = path_env;
        while (!rest.empty()) {
            const std::size_t colon = rest.find(':');
            std::string dir = rest.substr(0, colon);
            rest = colon == std::string::npos ? std::string{} : rest.substr(colon + 1);
            if (dir.empty()) dir = ".";
            const std::string candidate = dir + "/xfs_fsr";
            if (usable(candidate)) return candidate;
        }
    }
    for (const char* candidate : fixed)
        if (usable(candidate)) return candidate;
    return {};
}
} // namespace

class XfsDefragmenter final : public Defragmenter {
public:
    using Defragmenter::defragment;
    Result defragment(const fs::path& path, ProgressCallback callback, const Options& options) override {
        auto fail = [](const std::string& msg, int err) {
            log_error(msg);
            Result r = make_result(Status::Failed, "xfs", msg, err);
            r.preserves_inode = true;
            return r;
        };
        struct stat original {};
        if (lstat(path.c_str(), &original) != 0 || !S_ISREG(original.st_mode))
            return fail("XFS defragmentation requires a regular, non-symlink file: " + path.string(), EINVAL);
        std::error_code ec;
        const fs::path absolute_path = fs::canonical(path, ec);
        if (ec) return fail("Cannot resolve XFS file path: " + ec.message(), EINVAL);
        struct stat canonical_stat {};
        if (stat(absolute_path.c_str(), &canonical_stat) != 0 ||
            canonical_stat.st_dev != original.st_dev ||
            canonical_stat.st_ino != original.st_ino)
            return fail("XFS file path changed during validation: " + path.string(), EINVAL);
        const std::string fsr = resolve_xfs_fsr();
        if (fsr.empty())
            return fail("xfs_fsr not found in a trusted location (install xfsprogs" +
                        std::string(geteuid() == 0 ? "; as root PATH is ignored" : "") + ")", ENOENT);
        // Capture diagnostics (P3) instead of discarding them to /dev/null:
        // "no improvement", "insufficient space" and "not installed" must
        // be distinguishable.
        int pipe_fds[2];
        if (pipe(pipe_fds) != 0)
            return fail("Cannot create pipe for xfs_fsr output: " + std::string(std::strerror(errno)), errno);
        posix_spawn_file_actions_t actions;
        int result = posix_spawn_file_actions_init(&actions);
        if (result == 0) result = posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
        if (result == 0) result = posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDERR_FILENO);
        if (result == 0) result = posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
        if (result == 0) result = posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
        if (result != 0) {
            posix_spawn_file_actions_destroy(&actions);
            close(pipe_fds[0]); close(pipe_fds[1]);
            return fail("Cannot prepare xfs_fsr invocation: " + std::string(std::strerror(result)), result);
        }
        std::string program = fsr;
        std::string filename = absolute_path.string();
        char* arguments[] = {program.data(), filename.data(), nullptr};
        pid_t child = -1;
        result = posix_spawn(&child, program.c_str(), &actions, nullptr, arguments, environ);
        posix_spawn_file_actions_destroy(&actions);
        close(pipe_fds[1]);
        if (result != 0) {
            close(pipe_fds[0]);
            return fail("Unable to start xfs_fsr: " + std::string(std::strerror(result)), result);
        }
        // Drain output while waiting, with a timeout so a hung xfs_fsr
        // cannot hang the whole scan.
        std::string output;
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::seconds(options.xfs_timeout_seconds > 0 ? options.xfs_timeout_seconds : 0);
        bool timed_out = false;
        int status = 0;
        bool reaped = false;
        while (!reaped) {
            struct pollfd pfd {pipe_fds[0], POLLIN, 0};
            const int ready = poll(&pfd, 1, 200);
            if (ready > 0 && (pfd.revents & (POLLIN | POLLHUP)) != 0) {
                char buf[4096];
                const ssize_t n = read(pipe_fds[0], buf, sizeof(buf));
                if (n > 0 && output.size() < 65536)
                    output.append(buf, static_cast<std::size_t>(n));
            }
            const pid_t waited = waitpid(child, &status, WNOHANG);
            if (waited == child) reaped = true;
            if (!reaped && options.xfs_timeout_seconds > 0 &&
                std::chrono::steady_clock::now() > deadline) {
                timed_out = true;
                kill(child, SIGTERM);
                std::this_thread::sleep_for(std::chrono::seconds(5));
                if (waitpid(child, &status, WNOHANG) == 0) {
                    kill(child, SIGKILL);
                    waitpid(child, &status, 0);
                }
                reaped = true;
            }
        }
        close(pipe_fds[0]);
        while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
        if (timed_out)
            return fail("xfs_fsr timed out after " +
                        std::to_string(options.xfs_timeout_seconds) + "s for " + path.string() +
                        (output.empty() ? "" : ": " + output), ETIMEDOUT);
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            return fail("xfs_fsr failed for " + path.string() +
                        (output.empty() ? "" : ": " + output), EIO);
        if (!output.empty()) log_info("xfs_fsr: " + output);
        if (callback) callback(100, 100, path.filename().string());
        Result r = make_result(Status::Unchanged, "xfs",
            "xfs_fsr completed" + (output.empty() ? std::string{} : ": " + output));
        r.preserves_inode = true;
        return r;
    }
};

// Fragmentation analysis v2 (P1). Read-only. FIEMAP extents are reduced by
// reduce_extents (physical adjacency merged, ideal count, flags surfaced).
// Filesystems without FIEMAP fall back to SEEK_DATA/SEEK_HOLE data runs,
// explicitly labelled a different metric.
bool analyze_detailed(const fs::path& path, Analysis& analysis) {
    analysis = Analysis{};
    FileDescriptor file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) {
        log_error("Cannot open file for fragmentation analysis: " + path.string() +
                  ": " + std::strerror(errno));
        return false;
    }
    struct stat st {};
    if (fstat(file.get(), &st) != 0) {
        log_error("Cannot stat file for fragmentation analysis: " + path.string() +
                  ": " + std::strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        log_error("Fragmentation analysis requires a regular file: " + path.string());
        return false;
    }
    const FsInfo info = detect_filesystem(path);
    const std::uint64_t block_size = info.detection_ok ? info.block_size : 4096;
    const std::uint64_t file_size = static_cast<std::uint64_t>(st.st_size);
    if (st.st_size == 0) {
        analysis = reduce_extents({}, 0, block_size);
        return true;
    }
    std::vector<ExtentInfo> extents;
    if (collect_extents(file.get(), extents)) {
        analysis = reduce_extents(extents, file_size, block_size);
        return true;
    }
    // SEEK_DATA/SEEK_HOLE fallback: data runs, not physical extents.
    analysis.ok = true;
    analysis.file_size = file_size;
    analysis.data_runs_metric = true;
    analysis.ideal_extent_count = 1;
    off_t pos = 0;
    while (pos < st.st_size) {
        const off_t data_start = lseek(file.get(), pos, SEEK_DATA);
        if (data_start < 0) {
            if (errno == ENXIO) break;
            log_error("SEEK_DATA failed for " + path.string() + ": " + std::strerror(errno));
            analysis.ok = false;
            return false;
        }
        const off_t hole_start = lseek(file.get(), data_start, SEEK_HOLE);
        if (hole_start < 0) {
            log_error("SEEK_HOLE failed for " + path.string() + ": " + std::strerror(errno));
            analysis.ok = false;
            return false;
        }
        ++analysis.extent_count;
        ++analysis.raw_extent_count;
        analysis.total_blocks +=
            (static_cast<std::uint64_t>(hole_start - data_start) + block_size - 1) / block_size;
        pos = hole_start;
    }
    analysis.fragmented = analysis.extent_count > 1;
    analysis.fragmentation_score = static_cast<double>(analysis.extent_count);
    return true;
}

bool analyze_file(const fs::path& path, std::uint64_t& extent_count,
                  std::uint64_t& total_blocks) {
    Analysis analysis;
    if (!analyze_detailed(path, analysis)) return false;
    extent_count = analysis.extent_count;
    total_blocks = analysis.total_blocks;
    return true;
}

namespace {
// Per-file flags that make any handler unsafe or meaningless (P1).
// Returns an empty string when the file may proceed.
std::string file_flag_refusal(const fs::path& path) {
    FileDescriptor file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) return {};  // handler will report the open failure
    long flags = 0;
    if (ioctl(file.get(), FS_IOC_GETFLAGS, &flags) != 0) return {};  // unsupported: proceed
    if (flags & FS_IMMUTABLE_FL) return "file is immutable (FS_IMMUTABLE_FL)";
    if (flags & FS_APPEND_FL) return "file is append-only (FS_APPEND_FL)";
#ifdef FS_VERITY_FL
    if (flags & FS_VERITY_FL) return "file is fs-verity protected; layout is part of its identity";
#endif
    if (flags & FS_ENCRYPT_FL)
        return "file is fscrypt-encrypted; online defragmentation is unsupported "
               "and a copy could lose the encryption policy";
    return {};
}

std::string handler_name_for(long type) {
    switch (type) {
        case EXT4_SUPER_MAGIC: return "ext4";
        case BTRFS_SUPER_MAGIC: return "btrfs";
        case XFS_SUPER_MAGIC: return "xfs";
        case F2FS_SUPER_MAGIC: return "f2fs";
        default: return "generic";
    }
}
} // namespace

Result defragment_file(const fs::path& path, ProgressCallback callback,
                       const Options& options) {
    Result result;
    result.fs = detect_filesystem(path);
    result.storage = detect_storage(path);
    const FsInfo& info = result.fs;
    result.handler = handler_name_for(info.type);
    if (!info.detection_ok) {
        result.status = Status::Refused;
        result.message = "cannot detect filesystem for " + path.string() +
                         "; refusing rather than silently copying";
        log_error(result.message);
        return result;
    }
    if (info.read_only) {
        result.status = options.dry_run ? Status::DryRun : Status::Refused;
        result.message = info.name + " filesystem is mounted read-only: " + path.string();
        log_error(result.message);
        return result;
    }
    if (const std::string refusal = file_flag_refusal(path); !refusal.empty()) {
        result.status = options.dry_run ? Status::DryRun : Status::Refused;
        result.message = refusal + ": " + path.string();
        log_error(result.message);
        return result;
    }
    const bool native = info.policy == Policy::Native;
    if (info.policy == Policy::Refuse && !options.allow_generic_fallback) {
        result.status = options.dry_run ? Status::DryRun : Status::Refused;
        result.handler = "none";
        result.message = info.name + ": " + info.note + ": " + path.string();
        log_error(result.message);
        return result;
    }
    // Before analysis (P0.2): gates the work and makes the outcome honest.
    const bool have_before = analyze_detailed(path, result.before);
    if (result.storage.is_solid_state)
        log_warning(path.string() + " is on " +
                    storage_kind_name(result.storage.kind) +
                    " solid-state/flash media (" + result.storage.device +
                    "): defragmentation costs write endurance for little gain; "
                    "for free-space discard use fstrim (discard is not "
                    "defragmentation).");
    if (options.dry_run) {
        result.status = Status::DryRun;
        result.message = "dry-run: would use " +
            std::string(native ? result.handler : "generic") + " handler on " + info.name +
            " (" + info.note + "); storage " +
            storage_kind_name(result.storage.kind) +
            (result.storage.device.empty() ? std::string()
                                           : " (" + result.storage.device + ")") +
            "; extents " +
            (have_before ? std::to_string(result.before.extent_count) + " (ideal " +
                           std::to_string(result.before.ideal_extent_count) + ")"
                         : std::string("unknown")) +
            "; nothing written";
        return result;
    }
    if (have_before && !result.before.fragmented && !options.force &&
        result.before.file_size > 0) {
        result.status = Status::Unchanged;
        result.after = result.before;
        result.message = "already at ideal extent count (" +
            std::to_string(result.before.extent_count) + "); skipped (use --force to run anyway)";
        log_info(path.string() + ": " + result.message);
        return result;
    }
    if (!native && result.storage.is_solid_state && !options.allow_solid_state) {
        // The generic copy rewrites the whole file: on SSD/NVMe/flash that
        // is pure write endurance for no seek benefit. Native handlers
        // above proceed with the warning; this path needs explicit opt-in.
        result.status = Status::Refused;
        result.handler = "none";
        result.message = "refusing generic copy-and-rename on " +
            storage_kind_name(result.storage.kind) + " media (" +
            result.storage.device + "); pass --allow-solid-state to override: " +
            path.string();
        log_error(result.message);
        return result;
    }
    if (!native)
        log_warning(info.name + ": " + info.note + ": " + path.string());

    auto run_handler = [&](long type) -> Result {
        switch (type) {
            case EXT4_SUPER_MAGIC: { Ext4Defragmenter h; return h.defragment(path, callback, options); }
            case BTRFS_SUPER_MAGIC: { BtrfsDefragmenter h; return h.defragment(path, callback, options); }
            case XFS_SUPER_MAGIC: { XfsDefragmenter h; return h.defragment(path, callback, options); }
            case F2FS_SUPER_MAGIC: { F2fsDefragmenter h; return h.defragment(path, callback, options); }
            default: { GenericDefragmenter h; return h.defragment(path, callback, options); }
        }
    };

    Result outcome = native ? run_handler(info.type)
                            : run_handler(0);  // generic
    outcome.fs = info;
    outcome.storage = result.storage;
    outcome.before = result.before;
    if (!outcome.succeeded() && native) {
        if (!options.allow_generic_fallback ||
            (result.storage.is_solid_state && !options.allow_solid_state)) {
            // P0.3: no silent semantic downgrade. The generic copy changes
            // the inode and breaks reflinks/sharing; that needs opt-in.
            outcome.message += "; not falling back to the generic copy "
                               "(inode-changing, best-effort) without "
                               "--allow-generic-fallback";
            if (result.storage.is_solid_state && !options.allow_solid_state)
                outcome.message += " and --allow-solid-state (generic copy on "
                                   "solid-state media)";
            log_error(outcome.message);
            return outcome;
        }
        log_warning("Native defragmentation failed for " + path.string() + " (" + info.name +
                    "); falling back to the generic copy as explicitly allowed "
                    "(best-effort, inode will change).");
        GenericDefragmenter generic;
        outcome = generic.defragment(path, callback, options);
        outcome.fs = info;
        outcome.storage = result.storage;
        outcome.before = result.before;
    }
    if (outcome.succeeded()) {
        // After analysis (P0.2): improved vs unchanged is measured, not assumed.
        if (analyze_detailed(path, outcome.after) && have_before) {
            outcome.status = outcome.after.extent_count < result.before.extent_count
                ? Status::Improved : Status::Unchanged;
            outcome.message += "; extents " + std::to_string(result.before.extent_count) +
                               " -> " + std::to_string(outcome.after.extent_count) +
                               " (ideal " + std::to_string(outcome.after.ideal_extent_count) + ")";
        }
        log_info(path.string() + ": " + outcome.message);
    }
    return outcome;
}

bool defragment_file(const fs::path& path, ProgressCallback callback) {
    return defragment_file(path, callback, Options{}).succeeded();
}
} // namespace DefragCore
