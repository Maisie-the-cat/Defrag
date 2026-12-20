#include "../defrag_core.cpp"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Explicit checks instead of assert(): assert() disappears under -DNDEBUG,
// so a passing test run under -DNDEBUG would prove nothing. Every CHECK
// prints a FAIL message naming the failed condition and returns 1.
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAIL: " << #cond << " at " << __FILE__ << ":" << __LINE__ << '\n'; \
        return 1; \
    } \
} while (0)

#define CHECK_MSG(cond, msg) do { \
    if (!(cond)) { \
        std::cerr << "FAIL: " << msg << " (" << #cond << ") at " << __FILE__ << ":" << __LINE__ << '\n'; \
        return 1; \
    } \
} while (0)

namespace {
struct TemporaryDirectory {
    TemporaryDirectory() {
        // Create the test temp directory under the current working
        // directory, not /tmp: /tmp is publicly writable, and mkdtemp
        // there is flagged by cpp:S5443 even though mkdtemp creates
        // the directory itself 0700. The working directory (the repo
        // checkout when tests run) is not publicly writable.
        std::string pattern = (fs::current_path() / "defrag-test-XXXXXX").string();
        char* result = mkdtemp(pattern.data());
        if (!result) throw std::runtime_error("mkdtemp failed");
        path_ = result;
    }
    ~TemporaryDirectory() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const { return path_; }
private:
    fs::path path_;
};

void write_file(const fs::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    out << content;
    if (!out) throw std::runtime_error("failed to create test input");
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// True when the file has at least one hole: either the allocated block
// count is well below the file size, or SEEK_HOLE reports a hole.
bool file_is_sparse(const fs::path& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return false;
    // st_blocks is in 512-byte units; a fully allocated file has
    // st_blocks * 512 >= st_size (rounded up). Require clearly less.
    if (st.st_size > 0 && static_cast<std::uint64_t>(st.st_blocks) * 512ULL * 2ULL < static_cast<std::uint64_t>(st.st_size)) {
        return true;
    }
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const off_t hole = lseek(fd, 0, SEEK_HOLE);
    close(fd);
    // A hole starting at offset 0 means the file begins with unallocated space.
    return hole == 0;
}
}

int main() {
    TemporaryDirectory tmp;
    const fs::path dir = tmp.path();

    DefragCore::GenericDefragmenter defragmenter;
    const std::string payload(16387, 'x');

    const fs::path ordinary = dir / "ordinary.bin";
    write_file(ordinary, payload);
    CHECK(chmod(ordinary.c_str(), 0640) == 0);
    CHECK(defragmenter.defragment(ordinary, nullptr));
    CHECK(read_file(ordinary) == payload);
    struct stat ordinary_stat{};
    CHECK(stat(ordinary.c_str(), &ordinary_stat) == 0);
    CHECK((ordinary_stat.st_mode & 0777) == 0640);

    const fs::path empty = dir / "empty";
    write_file(empty, "");
    CHECK(defragmenter.defragment(empty, nullptr));
    CHECK(read_file(empty).empty());

    const fs::path matching_suffix = dir / "already.defrag_tmp";
    write_file(matching_suffix, payload);
    CHECK(defragmenter.defragment(matching_suffix, nullptr));
    CHECK(read_file(matching_suffix) == payload);

    const fs::path linked = dir / "linked.bin";
    write_file(linked, payload);
    const fs::path alias = dir / "alias.bin";
    CHECK(link(linked.c_str(), alias.c_str()) == 0);
    CHECK(!defragmenter.defragment(linked, nullptr));
    CHECK(read_file(linked) == payload);
    CHECK(read_file(alias) == payload);

    // Sparse-file preservation: a 1 MiB hole followed by a small block.
    const fs::path sparse = dir / "sparse.bin";
    {
        const int fd = open(sparse.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0);
        CHECK(lseek(fd, 1024 * 1024, SEEK_SET) == 1024 * 1024);
        const char tail[] = "SPARSE-END";
        CHECK(write(fd, tail, sizeof(tail) - 1) == static_cast<ssize_t>(sizeof(tail) - 1));
        CHECK(close(fd) == 0);
    }
    CHECK_MSG(file_is_sparse(sparse), "test fixture is not sparse before defragmentation");
    CHECK(defragmenter.defragment(sparse, nullptr));
    {
        const std::string contents = read_file(sparse);
        CHECK(contents.size() == static_cast<std::size_t>(1024 * 1024 + 10));
        CHECK(contents.substr(0, 1024 * 1024) == std::string(1024 * 1024, '\0'));
        CHECK(contents.substr(1024 * 1024) == "SPARSE-END");
    }
    CHECK_MSG(file_is_sparse(sparse), "sparse file lost its hole after generic defragmentation");

    // Generic fallback through the public entry point: defragment_file()
    // must succeed on a regular file on this filesystem and preserve content.
    const fs::path fallback = dir / "fallback.bin";
    write_file(fallback, payload);
    CHECK(DefragCore::defragment_file(fallback, nullptr));
    CHECK(read_file(fallback) == payload);

    // Long filename near NAME_MAX (255): a 200-character name must work,
    // because the temporary pattern ".<name>.defrag-XXXXXX" still fits.
    const std::string long_name(200, 'l');
    const fs::path long_file = dir / long_name;
    write_file(long_file, payload);
    CHECK(defragmenter.defragment(long_file, nullptr));
    CHECK(read_file(long_file) == payload);

    // A name so long the temporary pattern would exceed NAME_MAX must fail
    // cleanly: defragmentation returns false and the original is untouched.
    // 250 + 1 (".") + 13 (".defrag-XXXXXX") = 264 > 255.
    const std::string too_long_name(250, 't');
    const fs::path too_long_file = dir / too_long_name;
    write_file(too_long_file, payload);
    CHECK(!defragmenter.defragment(too_long_file, nullptr));
    CHECK(read_file(too_long_file) == payload);

    const fs::path fake_bin = dir / "bin";
    fs::create_directory(fake_bin);
    const fs::path fake_fsr = fake_bin / "xfs_fsr";
    const fs::path marker = dir / "xfs-argv.txt";
    {
        std::ofstream script(fake_fsr);
        script << "#!/bin/sh\nprintf '%s' \"$1\" > \"$XFS_FSR_TEST_MARKER\"\n";
    }
    CHECK(chmod(fake_fsr.c_str(), 0700) == 0);
    const char* old_path = std::getenv("PATH");
    const std::string saved_path = old_path ? old_path : "";
    CHECK(setenv("PATH", (fake_bin.string() + ":" + saved_path).c_str(), 1) == 0);
    CHECK(setenv("XFS_FSR_TEST_MARKER", marker.c_str(), 1) == 0);
    const fs::path xfs_input = dir / "xfs file; literal.bin";
    write_file(xfs_input, payload);
    DefragCore::XfsDefragmenter xfs_defragmenter;
    if (geteuid() == 0) {
        // Privilege model: as root, PATH is ignored, so the fake script in
        // a user-writable directory must NOT be executed.
        CHECK(!xfs_defragmenter.defragment(xfs_input, nullptr));
        CHECK(!fs::exists(marker));
    } else {
        CHECK(xfs_defragmenter.defragment(xfs_input, nullptr));
        CHECK(read_file(marker) == fs::canonical(xfs_input).string());
    }

    {
        std::ofstream script(fake_fsr);
        script << "#!/bin/sh\nexit 7\n";
    }
    CHECK(chmod(fake_fsr.c_str(), 0700) == 0);
    CHECK(!xfs_defragmenter.defragment(xfs_input, nullptr));
    if (old_path) CHECK(setenv("PATH", saved_path.c_str(), 1) == 0);
    else CHECK(unsetenv("PATH") == 0);
    CHECK(unsetenv("XFS_FSR_TEST_MARKER") == 0);

    // --check analysis: analyze_file() reports at least one extent for a
    // small regular file and returns true.
    const fs::path small = dir / "small.bin";
    write_file(small, payload);
    std::uint64_t extent_count = 0;
    std::uint64_t total_blocks = 0;
    CHECK(DefragCore::analyze_file(small, extent_count, total_blocks));
    CHECK_MSG(extent_count >= 1, "analyze_file reported zero extents for a non-empty file");


    // --- P0/P1 pure-function tests (no mounts needed) ---
    // ext4 move planning is in blocks, never bytes.
    CHECK(DefragCore::blocks_for_bytes(0, 4096) == 0);
    CHECK(DefragCore::blocks_for_bytes(1, 4096) == 1);
    CHECK(DefragCore::blocks_for_bytes(4096, 4096) == 1);
    CHECK(DefragCore::blocks_for_bytes(4097, 4096) == 2);
    {
        const auto chunks = DefragCore::plan_ext4_moves(70000, 32768);
        CHECK(chunks.size() == 3);
        CHECK(chunks[0].orig_start == 0 && chunks[0].len == 32768);
        CHECK(chunks[1].orig_start == 32768 && chunks[1].donor_start == 32768);
        CHECK(chunks[2].orig_start == 65536 && chunks[2].len == 4464);
        CHECK(DefragCore::plan_ext4_moves(0, 32768).empty());
    }
    // FIEMAP reduction: physically adjacent extents merge; a >128 MiB file
    // in two adjacent extents is ideally laid out, not fragmented.
    {
        const std::uint64_t mib = 1024ULL * 1024;
        std::vector<DefragCore::ExtentInfo> extents = {
            {0, 1000 * 4096ULL, 128 * mib, 0},
            {128 * mib, 1000 * 4096ULL + 128 * mib, 128 * mib, 0},
        };
        const auto a = DefragCore::reduce_extents(extents, 256 * mib, 4096);
        CHECK(a.raw_extent_count == 2);
        CHECK(a.extent_count == 1);
        CHECK(a.ideal_extent_count == 2);
        CHECK(!a.fragmented);
        // Same logical layout, physically scattered: fragmented.
        extents[1].physical = 900000 * 4096ULL;
        const auto b = DefragCore::reduce_extents(extents, 256 * mib, 4096);
        CHECK(b.extent_count == 2);
        CHECK(!b.fragmented);  // 2 extents is ideal for 256 MiB
        extents.push_back({256 * mib, 500000 * 4096ULL, 4096, 0});
        const auto c = DefragCore::reduce_extents(extents, 256 * mib, 4096);
        CHECK(c.extent_count == 3);
        CHECK(c.fragmented);
        CHECK(c.fragmentation_score > 1.0);
    }
    // Flags surface in analysis.
    {
        std::vector<DefragCore::ExtentInfo> extents = {
            {0, 4096, 4096, FIEMAP_EXTENT_SHARED | FIEMAP_EXTENT_UNWRITTEN},
        };
        const auto a = DefragCore::reduce_extents(extents, 4096, 4096);
        CHECK(a.shared);
        CHECK(a.unwritten);
        CHECK(a.total_blocks == 1);
    }
    // Detection policy table.
    CHECK(DefragCore::policy_for_magic(EXT4_SUPER_MAGIC) == DefragCore::Policy::Native);
    CHECK(DefragCore::policy_for_magic(BTRFS_SUPER_MAGIC) == DefragCore::Policy::Native);
    CHECK(DefragCore::policy_for_magic(XFS_SUPER_MAGIC) == DefragCore::Policy::Native);
    CHECK(DefragCore::policy_for_magic(F2FS_SUPER_MAGIC) == DefragCore::Policy::Native);
    CHECK(DefragCore::policy_for_magic(TMPFS_MAGIC) == DefragCore::Policy::Refuse);
    CHECK(DefragCore::policy_for_magic(OVERLAYFS_SUPER_MAGIC) == DefragCore::Policy::Refuse);
    CHECK(DefragCore::policy_for_magic(NFS_SUPER_MAGIC) == DefragCore::Policy::Refuse);
    CHECK(DefragCore::policy_for_magic(EXFAT_SUPER_MAGIC) == DefragCore::Policy::GenericWarn);
    CHECK(DefragCore::policy_for_magic(0x12345678) == DefragCore::Policy::Refuse);
    CHECK(DefragCore::fs_name_for_magic(F2FS_SUPER_MAGIC) == "F2FS");
    // Dry-run writes nothing and reports a plan; structured result fields set.
    {
        const fs::path dry = dir / "dry.bin";
        write_file(dry, payload);
        DefragCore::Options opts;
        opts.dry_run = true;
        const auto r = DefragCore::defragment_file(dry, nullptr, opts);
        CHECK(r.status == DefragCore::Status::DryRun);
        CHECK(read_file(dry) == payload);
        CHECK(!r.handler.empty());
    }
    // XFS handler resolves an absolute path: the fake xfs_fsr above was
    // found via PATH as a non-root user; as root PATH must be ignored.
    // (Behavioural check only where meaningful.)
    if (geteuid() == 0) {
        DefragCore::XfsDefragmenter xfs_root;
        DefragCore::Options opts;
        opts.xfs_timeout_seconds = 5;
        const auto r = xfs_root.defragment(xfs_input, nullptr, opts);
        // Either a real /usr/sbin/xfs_fsr ran (and likely failed on this
        // non-XFS file) or none was found; the fake PATH script must not
        // have been used, so the marker must be unchanged/absent content.
        CHECK(r.handler == "xfs");
    }


    // --- Storage detection with a fake sysfs tree (no real disks) ---
    {
        const fs::path sysfs = dir / "sysfs";
        auto make_disk = [&](const std::string& disk, const std::string& rotational,
                             const std::string& partition = "") {
            const fs::path disk_dir = sysfs / "devices" / "block" / disk;
            fs::create_directories(disk_dir / "queue");
            write_file(disk_dir / "queue" / "rotational", rotational + "\n");
            fs::create_directories(sysfs / "class" / "block");
            std::error_code ec;
            fs::create_directory_symlink(disk_dir, sysfs / "class" / "block" / disk, ec);
            if (ec) throw std::runtime_error("fake sysfs symlink failed");
            if (!partition.empty()) {
                const fs::path part_dir = disk_dir / partition;
                fs::create_directories(part_dir);
                write_file(part_dir / "partition", "1\n");
                fs::create_directory_symlink(part_dir,
                                             sysfs / "class" / "block" / partition, ec);
                if (ec) throw std::runtime_error("fake sysfs symlink failed");
            }
        };
        auto link_dev = [&](unsigned major_number, unsigned minor_number,
                            const std::string& name) {
            fs::create_directories(sysfs / "dev" / "block");
            std::error_code ec;
            fs::create_directory_symlink(
                sysfs / "class" / "block" / name,
                sysfs / "dev" / "block" /
                    (std::to_string(major_number) + ":" + std::to_string(minor_number)),
                ec);
            if (ec) throw std::runtime_error("fake sysfs symlink failed");
        };
        // NVMe partition -> parent disk, NVMe even though rotational file says 0.
        make_disk("nvme0n1", "0", "nvme0n1p2");
        link_dev(259, 2, "nvme0n1p2");
        {
            const auto st = DefragCore::detect_storage_for_device(259, 2, sysfs);
            CHECK(st.detection_ok);
            CHECK(st.kind == DefragCore::StorageKind::Nvme);
            CHECK(st.is_nvme && st.is_solid_state && st.rotational == 0);
            CHECK(st.device == "nvme0n1p2" && st.disk == "nvme0n1");
            CHECK(DefragCore::storage_kind_name(st.kind) == "nvme");
        }
        // SATA SSD and rotational HDD by queue/rotational.
        make_disk("sda", "0", "sda1");
        link_dev(8, 1, "sda1");
        {
            const auto st = DefragCore::detect_storage_for_device(8, 1, sysfs);
            CHECK(st.kind == DefragCore::StorageKind::Ssd);
            CHECK(!st.is_nvme && st.is_solid_state && st.disk == "sda");
        }
        make_disk("sdb", "1", "sdb1");
        link_dev(8, 17, "sdb1");
        {
            const auto st = DefragCore::detect_storage_for_device(8, 17, sysfs);
            CHECK(st.kind == DefragCore::StorageKind::Rotational);
            CHECK(!st.is_solid_state && st.rotational == 1);
        }
        // dm/LVM over NVMe + HDD slaves: mixed, never a single-medium claim.
        {
            const fs::path dm_dir = sysfs / "devices" / "block" / "dm-0";
            fs::create_directories(dm_dir / "queue");
            write_file(dm_dir / "queue" / "rotational", "0\n");
            fs::create_directories(dm_dir / "slaves");
            std::error_code ec;
            fs::create_directory_symlink(sysfs / "class" / "block" / "nvme0n1p2",
                                         dm_dir / "slaves" / "nvme0n1p2", ec);
            CHECK(!ec);
            fs::create_directory_symlink(sysfs / "class" / "block" / "sdb1",
                                         dm_dir / "slaves" / "sdb1", ec);
            CHECK(!ec);
            fs::create_directory_symlink(dm_dir, sysfs / "class" / "block" / "dm-0", ec);
            CHECK(!ec);
            link_dev(253, 0, "dm-0");
            const auto st = DefragCore::detect_storage_for_device(253, 0, sysfs);
            CHECK(st.kind == DefragCore::StorageKind::Mixed);
            CHECK(st.is_nvme && st.is_solid_state && st.rotational == -1);
            CHECK(st.underlying_devices.size() == 2);
        }
        // Loop device: virtual, backing media unknown, not claimed solid.
        make_disk("loop0", "0");
        link_dev(7, 0, "loop0");
        {
            const auto st = DefragCore::detect_storage_for_device(7, 0, sysfs);
            CHECK(st.kind == DefragCore::StorageKind::Virtual);
            CHECK(!st.is_solid_state && st.rotational == -1);
        }
        // Missing device: unknown, no guess.
        {
            const auto st = DefragCore::detect_storage_for_device(999, 999, sysfs);
            CHECK(!st.detection_ok);
            CHECK(st.kind == DefragCore::StorageKind::Unknown);
        }
    }

    std::cout << "Core regression tests passed\n";
    return 0;
}
