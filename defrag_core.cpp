#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits.h>
#include <memory>
#include <mutex>
#include <spawn.h>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/ext4.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <sys/wait.h>

namespace fs = std::filesystem;
extern char** environ;

#ifndef JFS_SUPER_MAGIC
#define JFS_SUPER_MAGIC 0x3153464a
#endif

#ifndef NAME_MAX
#define NAME_MAX 255
#endif

namespace DefragCore {
using ProgressCallback = void (*)(int, int, const std::string&);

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

class FilesystemDetector {
public:
    // Results are cached per parent directory so a scan over many files in
    // one directory does not repeat statfs for every file. Only successful
    // lookups are cached; failures are retried on the next call.
    static long get_fs_type(const fs::path& path) {
        fs::path parent = path.parent_path();
        if (parent.empty()) parent = fs::path(".");
        const std::string key = parent.string();
        {
            std::lock_guard<std::mutex> lock(cache_mutex());
            const auto found = cache().find(key);
            if (found != cache().end()) return found->second;
        }
        struct statfs sfs{};
        if (statfs(path.c_str(), &sfs) != 0) return 0;
        const long type = static_cast<long>(sfs.f_type);
        {
            std::lock_guard<std::mutex> lock(cache_mutex());
            cache()[key] = type;
        }
        return type;
    }

    static std::string get_fs_name(long type) {
        switch (type) {
            case EXT4_SUPER_MAGIC: return "Ext2/3/4";
            case BTRFS_SUPER_MAGIC: return "Btrfs";
            case XFS_SUPER_MAGIC: return "XFS";
            case JFS_SUPER_MAGIC: return "JFS";
            case MSDOS_SUPER_MAGIC: return "FAT16/32";
            case 0x5346544e: return "NTFS";
            default: return "Unknown";
        }
    }

private:
    static std::unordered_map<std::string, long>& cache() {
        static std::unordered_map<std::string, long> instance;
        return instance;
    }
    static std::mutex& cache_mutex() {
        static std::mutex instance;
        return instance;
    }
};

class Defragmenter {
public:
    virtual ~Defragmenter() = default;
    virtual bool defragment(const fs::path&, ProgressCallback) = 0;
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
    bool defragment(const fs::path& path, ProgressCallback callback) override {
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
        bool use_copy_file_range = true;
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
            original.st_mtim.tv_nsec != after_copy.st_mtim.tv_nsec || original.st_ctim.tv_sec != after_copy.st_ctim.tv_sec ||
            original.st_ctim.tv_nsec != after_copy.st_ctim.tv_nsec) {
            std::cerr << "Source changed while it was being copied; leaving original untouched.\n";
            cleanup();
            return false;
        }
        if (fchown(destination.get(), original.st_uid, original.st_gid) != 0 ||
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

class Ext4Defragmenter final : public Defragmenter {
public:
    bool defragment(const fs::path& path, ProgressCallback callback) override {
        FileDescriptor file(open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0) {
            log_error(std::string("Cannot open file for ext4 defragmentation: ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        struct stat st{};
        if (fstat(file.get(), &st) != 0) {
            log_error(std::string("Cannot stat file for ext4 defragmentation: ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        if (!S_ISREG(st.st_mode) || st.st_size == 0) {
            log_error(std::string("Ext4 defragmentation requires a non-empty regular file: ") + path.string());
            return false;
        }
        const std::string filename = path.filename().string();
        if (!temp_pattern_fits(filename, ".donor-")) {
            log_error(std::string("File name too long to create an ext4 donor file beside it "
                                  "(temporary name would exceed NAME_MAX=") +
                      std::to_string(NAME_MAX) + "): " + path.string());
            return false;
        }
        fs::path donor_path = path.parent_path() / ("." + filename + ".donor-XXXXXX");
        std::string pattern(donor_path.string());
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        FileDescriptor donor(mkstemp(writable.data()));
        if (donor.get() < 0) {
            log_error(std::string("Cannot create ext4 donor file beside source: ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        const fs::path donor_name(writable.data());
        const int alloc_result = posix_fallocate(donor.get(), 0, st.st_size);
        if (alloc_result != 0) {
            unlink(donor_name.c_str());
            if (alloc_result == ENOSPC) {
                log_error(std::string("Not enough free space to allocate the ext4 donor file for ") +
                          path.string() + " (needs " + std::to_string(st.st_size) +
                          " bytes): " + std::strerror(alloc_result) +
                          "; falling back to the generic copy.");
            } else {
                log_error(std::string("Cannot allocate ext4 donor file for ") + path.string() +
                          ": " + std::strerror(alloc_result));
            }
            return false;
        }
        move_extent request{};
        request.donor_fd = static_cast<__u32>(donor.get());
        request.len = static_cast<__u64>(st.st_size);
        const bool ok = ioctl(file.get(), EXT4_IOC_MOVE_EXT, &request) == 0;
        const int ioctl_error = errno;
        close(donor.release());
        unlink(donor_name.c_str());
        if (!ok) {
            log_error(std::string("Ext4 extent move failed for ") + path.string() +
                      ": " + std::strerror(ioctl_error) + "; falling back to the generic copy.");
            return false;
        }
        if (callback) callback(100, 100, filename);
        return true;
    }
};

class BtrfsDefragmenter final : public Defragmenter {
public:
    bool defragment(const fs::path& path, ProgressCallback callback) override {
        FileDescriptor file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
        if (file.get() < 0) {
            log_error(std::string("Cannot open file for btrfs defragmentation: ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        btrfs_ioctl_defrag_range_args args{};
        args.start = 0;
        args.len = UINT64_MAX;
        if (ioctl(file.get(), BTRFS_IOC_DEFRAG_RANGE, &args) != 0) {
            log_error(std::string("Btrfs defragmentation failed for ") + path.string() +
                      ": " + std::strerror(errno) + "; falling back to the generic copy.");
            return false;
        }
        if (callback) callback(100, 100, path.filename().string());
        return true;
    }
};

class XfsDefragmenter final : public Defragmenter {
public:
    bool defragment(const fs::path& path, ProgressCallback callback) override {
        struct stat original{};
        if (lstat(path.c_str(), &original) != 0 || !S_ISREG(original.st_mode)) {
            std::cerr << "XFS defragmentation requires a regular, non-symlink file.\n";
            return false;
        }
        std::error_code ec;
        const fs::path absolute_path = fs::canonical(path, ec);
        if (ec) {
            std::cerr << "Cannot resolve XFS file path: " << ec.message() << '\n';
            return false;
        }
        struct stat canonical_stat{};
        if (stat(absolute_path.c_str(), &canonical_stat) != 0 || canonical_stat.st_dev != original.st_dev ||
            canonical_stat.st_ino != original.st_ino) {
            std::cerr << "XFS file path changed during validation.\n";
            return false;
        }

        posix_spawn_file_actions_t actions;
        int result = posix_spawn_file_actions_init(&actions);
        if (result != 0) {
            std::cerr << "Cannot prepare xfs_fsr invocation: " << std::strerror(result) << '\n';
            return false;
        }
        result = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        if (result == 0) result = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        if (result != 0) {
            posix_spawn_file_actions_destroy(&actions);
            std::cerr << "Cannot configure xfs_fsr output: " << std::strerror(result) << '\n';
            return false;
        }

        std::string filename = absolute_path.string();
        char* arguments[] = {const_cast<char*>("xfs_fsr"), filename.data(), nullptr};
        pid_t child = -1;
        result = posix_spawnp(&child, "xfs_fsr", &actions, nullptr, arguments, environ);
        posix_spawn_file_actions_destroy(&actions);
        if (result != 0) {
            std::cerr << "Unable to start xfs_fsr (install xfsprogs): " << std::strerror(result) << '\n';
            return false;
        }

        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0) {
            std::cerr << "Unable to wait for xfs_fsr: " << std::strerror(errno) << '\n';
            return false;
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::cerr << "xfs_fsr failed for " << path << '\n';
            return false;
        }
        if (callback) callback(100, 100, path.filename().string());
        return true;
    }
};

// Fragmentation analysis using FIEMAP. Read-only: no writes are made.
// extent_count is the number of mapped extents (0 or 1 means contiguous);
// total_blocks counts filesystem blocks (st_blksize units) covered by those
// extents. Filesystems without FIEMAP support (for example tmpfs) fall back
// to counting data extents with SEEK_DATA/SEEK_HOLE. Returns false on
// error (for example, a non-regular file, or a filesystem where neither
// mechanism works).
bool analyze_file(const fs::path& path, std::uint64_t& extent_count, std::uint64_t& total_blocks) {
    extent_count = 0;
    total_blocks = 0;
    FileDescriptor file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0) {
        log_error(std::string("Cannot open file for fragmentation analysis: ") + path.string() +
                  ": " + std::strerror(errno));
        return false;
    }
    struct stat st{};
    if (fstat(file.get(), &st) != 0) {
        log_error(std::string("Cannot stat file for fragmentation analysis: ") + path.string() +
                  ": " + std::strerror(errno));
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        log_error(std::string("Fragmentation analysis requires a regular file: ") + path.string());
        return false;
    }
    const std::uint64_t block_size = st.st_blksize > 0 ? static_cast<std::uint64_t>(st.st_blksize) : 4096;
    if (st.st_size == 0) return true;

    constexpr std::uint32_t max_extents = 512;
    std::vector<char> buffer(sizeof(struct fiemap) + max_extents * sizeof(struct fiemap_extent));
    struct fiemap* fiemap = reinterpret_cast<struct fiemap*>(buffer.data());
    std::uint64_t start = 0;
    bool fiemap_supported = true;
    while (true) {
        std::memset(fiemap, 0, buffer.size());
        fiemap->fm_start = start;
        fiemap->fm_length = UINT64_MAX;
        fiemap->fm_flags = 0;
        fiemap->fm_extent_count = max_extents;
        if (ioctl(file.get(), FS_IOC_FIEMAP, fiemap) != 0) {
            const int ioctl_error = errno;
            if (ioctl_error == EOPNOTSUPP || ioctl_error == ENOSYS || ioctl_error == EINVAL) {
                // Filesystem has no FIEMAP support (for example tmpfs):
                // fall back to counting data extents with SEEK_DATA/SEEK_HOLE.
                fiemap_supported = false;
                break;
            }
            log_error(std::string("FIEMAP failed for ") + path.string() +
                      ": " + std::strerror(ioctl_error));
            return false;
        }
        if (fiemap->fm_mapped_extents == 0) break;
        bool last_seen = false;
        for (std::uint32_t i = 0; i < fiemap->fm_mapped_extents; ++i) {
            const struct fiemap_extent& extent = fiemap->fm_extents[i];
            ++extent_count;
            total_blocks += (extent.fe_length + block_size - 1) / block_size;
            if ((extent.fe_flags & FIEMAP_EXTENT_LAST) != 0) last_seen = true;
        }
        if (last_seen || fiemap->fm_mapped_extents < max_extents) break;
        const struct fiemap_extent& last_extent = fiemap->fm_extents[fiemap->fm_mapped_extents - 1];
        start = last_extent.fe_logical + last_extent.fe_length;
    }
    if (fiemap_supported) return true;

    // SEEK_DATA/SEEK_HOLE fallback: each contiguous run of data is one
    // extent. Holes contribute no blocks.
    extent_count = 0;
    total_blocks = 0;
    off_t pos = 0;
    while (pos < st.st_size) {
        const off_t data_start = lseek(file.get(), pos, SEEK_DATA);
        if (data_start < 0) {
            if (errno == ENXIO) break;  // The rest of the file is a hole.
            log_error(std::string("SEEK_DATA failed for ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        const off_t hole_start = lseek(file.get(), data_start, SEEK_HOLE);
        if (hole_start < 0) {
            log_error(std::string("SEEK_HOLE failed for ") + path.string() +
                      ": " + std::strerror(errno));
            return false;
        }
        ++extent_count;
        total_blocks += (static_cast<std::uint64_t>(hole_start - data_start) + block_size - 1) / block_size;
        pos = hole_start;
    }
    return true;
}

bool defragment_file(const fs::path& path, ProgressCallback callback) {
    const long fs_type = FilesystemDetector::get_fs_type(path);
    bool native = false;
    bool ok = false;
    switch (fs_type) {
        case EXT4_SUPER_MAGIC: { Ext4Defragmenter ext4; ok = ext4.defragment(path, callback); native = true; } break;
        case BTRFS_SUPER_MAGIC: { BtrfsDefragmenter btrfs; ok = btrfs.defragment(path, callback); native = true; } break;
        case XFS_SUPER_MAGIC: { XfsDefragmenter xfs; ok = xfs.defragment(path, callback); native = true; } break;
        default: { GenericDefragmenter generic; ok = generic.defragment(path, callback); } break;
    }
    if (ok) return true;
    if (!native) return false;
    // Native defragmentation failed (this also covers ext2/ext3, which share
    // EXT4_SUPER_MAGIC but do not support MOVE_EXT): retry with the generic
    // copy-based defragmenter instead of giving up.
    log_warning(std::string("Native defragmentation failed for ") + path.string() + " (" +
                FilesystemDetector::get_fs_name(fs_type) +
                "); falling back to the generic copy.");
    log_info(std::string("Falling back to generic defragmentation for ") + path.string());
    GenericDefragmenter generic;
    return generic.defragment(path, callback);
}

long get_fs_type(const fs::path& path) { return FilesystemDetector::get_fs_type(path); }
std::string get_fs_name(long type) { return FilesystemDetector::get_fs_name(type); }
} // namespace DefragCore
