#pragma once
// Public core API for Universal Defrag.
//
// Structured results (P3): every defragmentation attempt reports what
// handler ran, whether the layout improved, stayed the same, was refused
// or failed, and the extent analysis before/after where available.
// "Success" therefore no longer merely means "an ioctl returned 0".
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace DefragCore {
using ProgressCallback = void (*)(int, int, const std::string&);

void set_verbose(bool verbose);
bool verbose_enabled();
void log_error(const std::string& message);
void log_warning(const std::string& message);
void log_info(const std::string& message);

// Per-filesystem policy (P1): what dispatch may do without extra opt-in.
enum class Policy {
    Native,       // filesystem-native per-file handler exists
    GenericWarn,  // no native handler; best-effort copy with a warning
    Refuse,       // defragmentation is meaningless or unsafe here
};

enum class Status {
    Improved,   // handler ran and merged extent count decreased
    Unchanged,  // handler ran (or was skipped) and layout did not improve
    Refused,    // policy/pre-check refused; nothing was written
    Failed,     // handler attempted and failed
    DryRun,     // --dry-run: analysis and plan only, nothing written
};

struct FsInfo {
    bool detection_ok = false;
    long type = 0;                 // statfs f_type magic
    std::string name = "Unknown";
    Policy policy = Policy::Refuse;
    bool read_only = false;        // statfs ST_RDONLY
    std::uint64_t block_size = 4096;  // statfs f_bsize
    std::string note;              // policy explanation for the user
};

struct ExtentInfo {
    std::uint64_t logical = 0;
    std::uint64_t physical = 0;
    std::uint64_t length = 0;
    std::uint32_t flags = 0;  // FIEMAP_EXTENT_* bits
};

struct Analysis {
    bool ok = false;
    std::uint64_t file_size = 0;
    std::uint64_t raw_extent_count = 0;    // FIEMAP extents as reported
    std::uint64_t extent_count = 0;        // after merging physical neighbours
    std::uint64_t ideal_extent_count = 0;  // best achievable at max extent size
    std::uint64_t total_blocks = 0;        // filesystem blocks (f_bsize units)
    double fragmentation_score = 0.0;      // 0 = ideal, grows with excess extents
    bool fragmented = false;               // extent_count > ideal_extent_count
    bool data_runs_metric = false;         // SEEK_DATA fallback, not physical extents
    bool shared = false;                   // FIEMAP_EXTENT_SHARED (reflinked)
    bool inline_data = false;              // data stored in metadata
    bool encoded = false;                  // compressed/encrypted extents
    bool unwritten = false;                // preallocated unwritten extents
    bool delalloc = false;                 // delayed allocation, location unknown
    bool not_aligned = false;
};

// Storage-media detection for the device backing a path's filesystem.
// Kind is aggregated over underlying devices for dm/LVM/RAID (slaves):
// Mixed means solid-state and rotational devices are both present, so no
// single-medium claim is made. Unknown means sysfs gave no usable answer
// (e.g. anonymous btrfs st_dev, network/memory filesystem); never guessed.
enum class StorageKind { Unknown, Rotational, Ssd, Nvme, Mixed, Virtual };

struct StorageInfo {
    bool detection_ok = false;
    StorageKind kind = StorageKind::Unknown;
    bool is_solid_state = false;  // SSD, NVMe or flash (incl. mixed-solid)
    bool is_nvme = false;
    int rotational = -1;          // 1 rotational, 0 solid-state, -1 unknown/mixed
    std::string device;           // e.g. "nvme0n1p2", "sda1", "dm-0"
    std::string disk;             // parent disk for a partition, else device
    std::string transport;        // "nvme", "sata", ... where sysfs exposes it
    std::vector<std::string> underlying_devices;  // dm/md slaves, recursively
    std::string note;
};

struct Options {
    // P0: native failure no longer silently downgrades to the inode-changing
    // generic copy. The copy fallback after a native failure, and generic
    // handling of an unrecognised filesystem, require this explicit opt-in.
    bool allow_generic_fallback = false;
    bool dry_run = false;   // analyse and report the plan; write nothing
    bool force = false;     // run even when already at the ideal extent count
    // Solid-state media: native handlers proceed with a warning, but the
    // generic copy (whole-file rewrite) is refused on SSD/NVMe/flash
    // unless this explicit override is given.
    bool allow_solid_state = false;
    int xfs_timeout_seconds = 1800;  // xfs_fsr timeout; 0 disables
};

struct Result {
    Status status = Status::Failed;
    int error_number = 0;  // errno where applicable, else 0
    std::string handler;   // "ext4", "btrfs", "xfs", "f2fs", "generic", "none"
    std::string message;
    FsInfo fs;
    StorageInfo storage;
    Analysis before;
    Analysis after;
    bool preserves_inode = false;
    bool may_break_reflinks = false;
    bool succeeded() const {
        return status == Status::Improved || status == Status::Unchanged ||
               status == Status::DryRun;
    }
};

// Detection / policy (P1). detect_filesystem never guesses: on stat/statfs
// failure detection_ok is false and policy is Refuse.
FsInfo detect_filesystem(const std::filesystem::path& path);
Policy policy_for_magic(long type);
std::string fs_name_for_magic(long type);
long get_fs_type(const std::filesystem::path& path);
std::string get_fs_name(long type);

// Analysis v2 (P1). reduce_extents is a pure function over synthetic or
// FIEMAP extent lists so it is unit-testable without a real filesystem.
Analysis reduce_extents(const std::vector<ExtentInfo>& extents,
                        std::uint64_t file_size, std::uint64_t block_size);
bool analyze_detailed(const std::filesystem::path& path, Analysis& analysis);
// Legacy wrapper: merged extent count and total blocks.
bool analyze_file(const std::filesystem::path& path, std::uint64_t& extent_count,
                  std::uint64_t& total_blocks);

// ext4 move planning (P0), pure helpers for unit tests. move_extent lengths
// and offsets are in filesystem blocks, never bytes.
std::uint64_t blocks_for_bytes(std::uint64_t bytes, std::uint64_t block_size);
struct MoveChunk { std::uint64_t orig_start; std::uint64_t donor_start; std::uint64_t len; };
std::vector<MoveChunk> plan_ext4_moves(std::uint64_t total_blocks,
                                       std::uint64_t max_chunk_blocks);

// Storage-media detection. sysfs_root is injectable for unit tests with a
// fake sysfs tree; production callers use the default "/sys".
StorageInfo detect_storage(const std::filesystem::path& path,
                           const std::filesystem::path& sysfs_root = "/sys",
                           const std::filesystem::path& mounts_path = "/proc/mounts");
StorageInfo detect_storage_for_device(unsigned major_number, unsigned minor_number,
                                      const std::filesystem::path& sysfs_root = "/sys");
std::string storage_kind_name(StorageKind kind);
// Rotational-media probe for SSD/flash guidance (P3). Returns 1 rotational,
// 0 solid-state/flash, -1 unknown.
int media_rotational(const std::filesystem::path& path);

Result defragment_file(const std::filesystem::path& path, ProgressCallback callback,
                       const Options& options);
// Legacy bool wrapper (default options: no silent generic fallback).
bool defragment_file(const std::filesystem::path& path, ProgressCallback callback);
}  // namespace DefragCore
