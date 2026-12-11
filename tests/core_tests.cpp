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
    CHECK(xfs_defragmenter.defragment(xfs_input, nullptr));
    CHECK(read_file(marker) == fs::canonical(xfs_input).string());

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

    std::cout << "Core regression tests passed\n";
    return 0;
}
