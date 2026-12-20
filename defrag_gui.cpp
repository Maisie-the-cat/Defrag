#include <ncurses.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "defrag_core.h"

namespace fs = std::filesystem;
namespace {
constexpr int HEADER_HEIGHT = 3;
constexpr int STATUS_HEIGHT = 5;
constexpr int LEGEND_HEIGHT = 3;
constexpr const char* kVersion = "defrag 0.1.0";
enum ColorPair { DEFAULT_PAIR = 1, HIGHLIGHT_PAIR, FRAGMENTED_PAIR, BORDER_PAIR, ACTIVE_PAIR };

// Set by 'q'/'Q' in the UI loop and by SIGINT/SIGTERM. The worker checks it
// between files (and while collecting) and stops after the current file.
std::atomic<bool> cancel_requested{false};
bool g_ncurses_active = false;
std::string g_target;
DefragCore::Options g_options;

struct UiState {
    std::mutex mutex;
    int progress = 0;          // per-file percent, 0-100
    int overall_progress = 0;  // overall percent, bytes processed / total bytes
    std::string status = "Initializing...";
    std::string file;
    bool done = false;
    bool last_failed = false;
    std::uint64_t processed = 0;
    std::uint64_t succeeded = 0;
    std::uint64_t failed = 0;
    std::uint64_t skipped = 0;
    std::uint64_t total_bytes = 0;
    std::uint64_t bytes_before_current = 0;
    std::uint64_t current_file_size = 0;
} state;

WINDOW *header_win = nullptr, *map_win = nullptr, *status_win = nullptr, *legend_win = nullptr;

void set_status(const std::string& status, const std::string& file = {}) {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.status = status;
    if (!file.empty()) state.file = file;
}

void set_status_failed(const std::string& status, const std::string& file = {}) {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.status = status;
    state.last_failed = true;
    if (!file.empty()) state.file = file;
}

void init_ncurses() {
    initscr();
    g_ncurses_active = true;
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);
    curs_set(0);
    start_color();
    init_pair(DEFAULT_PAIR, COLOR_WHITE, COLOR_BLUE);
    init_pair(HIGHLIGHT_PAIR, COLOR_YELLOW, COLOR_BLUE);
    init_pair(FRAGMENTED_PAIR, COLOR_RED, COLOR_BLUE);
    init_pair(BORDER_PAIR, COLOR_CYAN, COLOR_BLUE);
    init_pair(ACTIVE_PAIR, COLOR_BLACK, COLOR_WHITE);
    bkgd(COLOR_PAIR(DEFAULT_PAIR));
    clear();
}

void destroy_windows() {
    if (header_win) { delwin(header_win); header_win = nullptr; }
    if (map_win) { delwin(map_win); map_win = nullptr; }
    if (status_win) { delwin(status_win); status_win = nullptr; }
    if (legend_win) { delwin(legend_win); legend_win = nullptr; }
}

void create_windows() {
    int max_y, max_x;
    getmaxyx(stdscr, max_y, max_x);
    if (max_y < HEADER_HEIGHT + STATUS_HEIGHT + LEGEND_HEIGHT + 3 || max_x < 20) {
        endwin();
        g_ncurses_active = false;
        throw std::runtime_error("Terminal too small; resize to at least 20 columns and 14 rows.");
    }
    header_win = newwin(HEADER_HEIGHT, max_x, 0, 0);
    status_win = newwin(STATUS_HEIGHT, max_x, max_y - STATUS_HEIGHT - LEGEND_HEIGHT, 0);
    legend_win = newwin(LEGEND_HEIGHT, max_x, max_y - LEGEND_HEIGHT, 0);
    map_win = newwin(max_y - HEADER_HEIGHT - STATUS_HEIGHT - LEGEND_HEIGHT, max_x, HEADER_HEIGHT, 0);
    for (WINDOW* win : {header_win, map_win, status_win, legend_win}) wbkgd(win, COLOR_PAIR(DEFAULT_PAIR));
}

// Resize handler: only recreate when the terminal is big enough; otherwise
// keep the old windows rather than destroying the UI with stale sizes.
bool recreate_windows() {
    int max_y, max_x;
    getmaxyx(stdscr, max_y, max_x);
    if (max_y < HEADER_HEIGHT + STATUS_HEIGHT + LEGEND_HEIGHT + 3 || max_x < 20) return false;
    destroy_windows();
    create_windows();
    return true;
}

void draw_header(const std::string& target) {
    if (!header_win) return;
    werase(header_win);
    wattron(header_win, COLOR_PAIR(BORDER_PAIR));
    box(header_win, 0, 0);
    wattroff(header_win, COLOR_PAIR(BORDER_PAIR));
    const int width = getmaxx(header_win);
    mvwaddnstr(header_win, 1, 2, "Universal Defragmenter", std::max(0, width - 4));
    const int path_x = std::max(2, width - static_cast<int>(target.size()) - 3);
    mvwaddnstr(header_win, 1, path_x, target.c_str(), std::max(0, width - path_x - 2));
}

void draw_legend() {
    if (!legend_win) return;
    werase(legend_win);
    wattron(legend_win, COLOR_PAIR(BORDER_PAIR));
    box(legend_win, 0, 0);
    wattroff(legend_win, COLOR_PAIR(BORDER_PAIR));
    mvwaddstr(legend_win, 1, 2, "Progress map: completed files highlighted; q cancels after current file");
}

// Redraw the map with runs, not per-cell attron/division-mod: precompute the
// inner size once, then draw each row as at most two mvwhline runs.
void draw_map(int progress) {
    if (!map_win) return;
    werase(map_win);
    wattron(map_win, COLOR_PAIR(BORDER_PAIR));
    box(map_win, 0, 0);
    wattroff(map_win, COLOR_PAIR(BORDER_PAIR));
    const int height = getmaxy(map_win);
    const int width = getmaxx(map_win);
    const int inner_w = std::max(0, width - 2);
    const int inner_h = std::max(0, height - 2);
    if (inner_w == 0 || inner_h == 0) return;
    const int usable = inner_h * inner_w;
    const int filled = usable * std::clamp(progress, 0, 100) / 100;
    for (int y = 0; y < inner_h; ++y) {
        const int row_start = y * inner_w;
        const int row_filled = std::clamp(filled - row_start, 0, inner_w);
        if (row_filled > 0) {
            wattron(map_win, COLOR_PAIR(HIGHLIGHT_PAIR));
            mvwhline(map_win, y + 1, 1, ' ', row_filled);
            wattroff(map_win, COLOR_PAIR(HIGHLIGHT_PAIR));
        }
        if (row_filled < inner_w) {
            wattron(map_win, COLOR_PAIR(DEFAULT_PAIR));
            mvwhline(map_win, y + 1, 1 + row_filled, '.', inner_w - row_filled);
            wattroff(map_win, COLOR_PAIR(DEFAULT_PAIR));
        }
    }
}

void draw_status() {
    if (!status_win) return;
    int progress = 0;
    int overall = 0;
    std::string status_text;
    std::string file_text;
    bool last_failed = false;
    std::uint64_t processed = 0, succeeded = 0, failed = 0, skipped = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        progress = state.progress;
        overall = state.overall_progress;
        status_text = state.status;
        file_text = state.file;
        last_failed = state.last_failed;
        processed = state.processed;
        succeeded = state.succeeded;
        failed = state.failed;
        skipped = state.skipped;
    }
    werase(status_win);
    wattron(status_win, COLOR_PAIR(BORDER_PAIR));
    box(status_win, 0, 0);
    wattroff(status_win, COLOR_PAIR(BORDER_PAIR));
    const int width = getmaxx(status_win) - 4;
    // FRAGMENTED_PAIR: the status line turns red when the last file failed.
    if (last_failed) wattron(status_win, COLOR_PAIR(FRAGMENTED_PAIR));
    mvwaddnstr(status_win, 1, 2, ("Status: " + status_text).c_str(), width);
    if (last_failed) wattroff(status_win, COLOR_PAIR(FRAGMENTED_PAIR));
    mvwaddnstr(status_win, 2, 2, ("File: " + file_text).c_str(), width);
    mvwprintw(status_win, 3, 2, "Progress: %d%%  Overall: %d%%  (%llu processed, %llu ok, %llu failed, %llu skipped)",
              progress, overall,
              static_cast<unsigned long long>(processed),
              static_cast<unsigned long long>(succeeded),
              static_cast<unsigned long long>(failed),
              static_cast<unsigned long long>(skipped));
}

// Only redraw the map when progress actually changes; the status window is
// cheap and is redrawn every tick. `force` (e.g. after a resize) resets the
// remembered progress so the map is drawn again.
void update_ui(bool force = false) {
    static int last_drawn_progress = -1;
    static int last_drawn_overall = -1;
    int progress = 0;
    int overall = 0;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        progress = state.progress;
        overall = state.overall_progress;
    }
    if (force) {
        last_drawn_progress = -1;
        last_drawn_overall = -1;
    }
    // The map shows overall progress, so redraw it when either changes.
    if (progress != last_drawn_progress || overall != last_drawn_overall) {
        draw_map(overall);
        last_drawn_progress = progress;
        last_drawn_overall = overall;
    }
    draw_status();
    draw_legend();
    if (header_win) wnoutrefresh(header_win);
    if (map_win) wnoutrefresh(map_win);
    if (status_win) wnoutrefresh(status_win);
    if (legend_win) wnoutrefresh(legend_win);
    doupdate();
}

void cleanup_ncurses() {
    destroy_windows();
    if (g_ncurses_active) {
        endwin();
        g_ncurses_active = false;
    }
}

void progress_callback_ui(int current, int total, const std::string& filename) {
    std::lock_guard<std::mutex> lock(state.mutex);
    state.progress = total > 0 ? std::clamp((current * 100) / total, 0, 100) : 0;
    state.file = filename;
    state.status = "Defragmenting...";
    state.last_failed = false;
    if (state.total_bytes > 0 && total > 0) {
        const std::uint64_t done_in_file =
            state.current_file_size * static_cast<std::uint64_t>(std::clamp(current, 0, total)) /
            static_cast<std::uint64_t>(total);
        state.overall_progress = static_cast<int>(
            std::clamp((state.bytes_before_current + done_in_file) * 100 / state.total_bytes,
                       static_cast<std::uint64_t>(0), static_cast<std::uint64_t>(100)));
    } else {
        state.overall_progress = state.progress;
    }
}

bool is_temp_file(const fs::path& path) {
    const std::string name = path.filename().string();
    if (name.empty() || name[0] != '.') return false;
    return name.find(".defrag-") != std::string::npos || name.find(".donor-") != std::string::npos;
}

// Record (st_dev, st_ino) for a path; returns false when the file was already
// visited (e.g. reached via a second hard link / symlink target) or cannot
// be stat'ed. Callers only add regular, non-symlink files.
bool mark_visited(const fs::path& path, std::set<std::pair<dev_t, ino_t>>& visited) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return false;
    return visited.insert({st.st_dev, st.st_ino}).second;
}

// Collect regular files first (so total bytes / overall progress are known
// before any defragmentation starts). Symlinked directories and symlinked
// files are never followed or processed, temp files are skipped, and a file
// already seen by (st_dev, st_ino) is not collected twice.
void collect_files(const fs::path& path, std::vector<fs::path>& out,
                   std::set<std::pair<dev_t, ino_t>>& visited) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(path, ec);
    if (ec) {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.skipped;
        return;
    }
    if (fs::is_symlink(st)) {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.skipped;
        return;
    }
    if (fs::is_directory(st)) {
        // No follow_directory_symlink: symlinked directories inside are
        // reported by the iterator but skipped via symlink_status below.
        fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end;
        if (ec) {
            DefragCore::log_warning("Directory scan error for " + path.string() + ": " + ec.message());
            return;
        }
        for (; it != end && !cancel_requested.load(); it.increment(ec)) {
            if (ec) {
                DefragCore::log_warning("Directory scan error: " + ec.message());
                ec.clear();
                continue;
            }
            std::error_code entry_ec;
            const fs::file_status entry_st = it->symlink_status(entry_ec);
            if (entry_ec) continue;
            if (fs::is_symlink(entry_st)) {
                std::lock_guard<std::mutex> lock(state.mutex);
                ++state.skipped;
                continue;
            }
            if (!fs::is_regular_file(entry_st)) continue;
            if (is_temp_file(it->path())) {
                std::lock_guard<std::mutex> lock(state.mutex);
                ++state.skipped;
                continue;
            }
            if (!mark_visited(it->path(), visited)) {
                std::lock_guard<std::mutex> lock(state.mutex);
                ++state.skipped;
                continue;
            }
            out.push_back(it->path());
        }
        return;
    }
    if (!fs::is_regular_file(st)) {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.skipped;
        return;
    }
    if (is_temp_file(path)) {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.skipped;
        return;
    }
    if (!mark_visited(path, visited)) {
        std::lock_guard<std::mutex> lock(state.mutex);
        ++state.skipped;
        return;
    }
    out.push_back(path);
}

std::uint64_t file_size_or_zero(const fs::path& path) {
    std::error_code ec;
    const std::uint64_t size = fs::file_size(path, ec);
    return ec ? 0 : size;
}

void process_path_gui(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(path, ec)) || ec) {
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            ++state.failed;
            state.last_failed = true;
        }
        set_status_failed("Error: path does not exist.", path.string());
        DefragCore::log_error("Path does not exist: " + path.string());
        return;
    }
    std::vector<fs::path> files;
    std::set<std::pair<dev_t, ino_t>> visited;
    collect_files(path, files, visited);
    if (cancel_requested.load()) {
        set_status("Cancelled.", path.filename().string());
        return;
    }
    std::uint64_t total = 0;
    for (const fs::path& file : files) total += file_size_or_zero(file);
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.total_bytes = total;
        state.bytes_before_current = 0;
        state.current_file_size = 0;
    }
    std::uint64_t bytes_done = 0;
    for (const fs::path& file : files) {
        if (cancel_requested.load()) {
            set_status("Cancelled.", file.filename().string());
            break;
        }
        const std::uint64_t size = file_size_or_zero(file);
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.progress = 0;
            state.overall_progress = total > 0 ? static_cast<int>(bytes_done * 100 / total) : 0;
            state.status = "Analyzing...";
            state.file = file.filename().string();
            state.current_file_size = size;
            state.bytes_before_current = bytes_done;
        }
        const DefragCore::FsInfo info = DefragCore::detect_filesystem(file);
        const DefragCore::StorageInfo storage = DefragCore::detect_storage(file);
        set_status("Processing " + info.name + " on " +
                       DefragCore::storage_kind_name(storage.kind) + " storage...",
                   file.filename().string());
        const DefragCore::Result result =
            DefragCore::defragment_file(file, progress_callback_ui, g_options);
        const bool ok = result.succeeded();
        bytes_done += size;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            ++state.processed;
            if (ok) {
                ++state.succeeded;
                state.last_failed = false;
                state.progress = 100;
            } else {
                ++state.failed;
                state.last_failed = true;
            }
            state.bytes_before_current = bytes_done;
            state.current_file_size = 0;
            state.overall_progress = total > 0 ? static_cast<int>(std::clamp(bytes_done * 100 / total,
                                                                              static_cast<std::uint64_t>(0),
                                                                              static_cast<std::uint64_t>(100))) : 0;
        }
        if (ok) {
            set_status(result.message, file.filename().string());
        } else {
            set_status_failed("Failed or unsupported.", file.filename().string());
            DefragCore::log_error("Failed to defragment: " + file.string());
        }
    }
    if (cancel_requested.load()) {
        set_status("Cancelled.", path.filename().string());
    } else if (files.empty()) {
        set_status("Nothing to do.", path.filename().string());
    }
}

std::string json_escape(const std::string& in) {
    std::string out;
    for (char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else out += c;
        }
    }
    return out;
}

const char* status_name(DefragCore::Status status) {
    switch (status) {
        case DefragCore::Status::Improved: return "improved";
        case DefragCore::Status::Unchanged: return "unchanged";
        case DefragCore::Status::Refused: return "refused";
        case DefragCore::Status::Failed: return "failed";
        case DefragCore::Status::DryRun: return "dry-run";
    }
    return "failed";
}

std::string storage_json_fields(const DefragCore::StorageInfo& st) {
    std::string out = ",\"storage\":\"" +
        DefragCore::storage_kind_name(st.kind) +
        "\",\"storage_device\":\"" + json_escape(st.device) +
        "\",\"is_ssd\":" + (st.is_solid_state && !st.is_nvme ? "true" : "false") +
        ",\"is_nvme\":" + (st.is_nvme ? "true" : "false") +
        ",\"is_solid_state\":" + (st.is_solid_state ? "true" : "false") +
        ",\"rotational\":" +
        (st.rotational < 0 ? std::string("null") : (st.rotational ? "true" : "false")) +
        ",\"underlying_devices\":[";
    for (size_t i = 0; i < st.underlying_devices.size(); ++i) {
        if (i) out += ",";
        out += "\"" + json_escape(st.underlying_devices[i]) + "\"";
    }
    out += "]";
    return out;
}

// Non-interactive modes (P3): --check (analysis), --dry-run (plan only),
// --batch (defragment without ncurses; used by loop-image tests and
// scripts). --report-json emits one JSON object per file for scripting.
int run_batch(const fs::path& path, bool check_mode, bool report_json) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(path, ec)) || ec) {
        std::cerr << path.string() << ": cannot access path\n";
        return 1;
    }
    std::vector<fs::path> files;
    std::set<std::pair<dev_t, ino_t>> visited;
    collect_files(path, files, visited);
    int failures = 0;
    for (const fs::path& file : files) {
        if (cancel_requested.load()) {
            std::cerr << "Cancelled.\n";
            return 1;
        }
        if (check_mode) {
            DefragCore::Analysis a;
            if (!DefragCore::analyze_detailed(file, a)) {
                std::cerr << file.string() << ": analysis failed\n";
                ++failures;
                continue;
            }
            const DefragCore::FsInfo info = DefragCore::detect_filesystem(file);
            const DefragCore::StorageInfo storage = DefragCore::detect_storage(file);
            if (report_json) {
                std::cout << "{\"path\":\"" << json_escape(file.string())
                          << "\",\"filesystem\":\"" << json_escape(info.name)
                          << "\",\"extents\":" << a.extent_count
                          << ",\"raw_extents\":" << a.raw_extent_count
                          << ",\"ideal_extents\":" << a.ideal_extent_count
                          << ",\"blocks\":" << a.total_blocks
                          << ",\"fragmented\":" << (a.fragmented ? "true" : "false")
                          << ",\"metric\":\"" << (a.data_runs_metric ? "data-runs" : "extents")
                          << "\",\"shared\":" << (a.shared ? "true" : "false")
                          << storage_json_fields(storage) << "}\n";
            } else {
                std::cout << file.string() << " [" << info.name << "]: "
                          << a.extent_count << (a.data_runs_metric ? " data runs" : " extents")
                          << " (ideal " << a.ideal_extent_count << ", " << a.total_blocks
                          << " blocks) — " << (a.fragmented ? "fragmented" : "contiguous")
                          << (a.shared ? ", reflink-shared" : "")
                          << ", storage " << DefragCore::storage_kind_name(storage.kind)
                          << (storage.device.empty() ? "" : " (" + storage.device + ")")
                          << '\n';
            }
            continue;
        }
        const DefragCore::Result r = DefragCore::defragment_file(file, nullptr, g_options);
        if (report_json) {
            std::cout << "{\"path\":\"" << json_escape(file.string())
                      << "\",\"filesystem\":\"" << json_escape(r.fs.name)
                      << "\",\"handler\":\"" << json_escape(r.handler)
                      << "\",\"status\":\"" << status_name(r.status)
                      << "\",\"extents_before\":" << r.before.extent_count
                      << ",\"extents_after\":" << r.after.extent_count
                      << storage_json_fields(r.storage)
                      << ",\"message\":\"" << json_escape(r.message) << "\"}\n";
        } else {
            std::cout << file.string() << " [" << r.fs.name << "/" << r.handler
                      << ", storage " << DefragCore::storage_kind_name(r.storage.kind)
                      << "]: " << status_name(r.status) << " — " << r.message << '\n';
        }
        if (!r.succeeded()) ++failures;
    }
    if (files.empty() && !cancel_requested.load())
        std::cout << "No regular files to process.\n";
    return failures > 0 || cancel_requested.load() ? 1 : 0;
}

void print_usage(std::ostream& out, const char* prog) {
    out << "Usage: " << prog << " [options] <path>\n"
        << "Options:\n"
        << "  --check       Analyse fragmentation only; do not defragment\n"
        << "  --dry-run     Report the plan per file; write nothing\n"
        << "  --batch       Defragment without the ncurses UI (scripts/tests)\n"
        << "  --report-json Machine-readable JSON-lines output (batch/check/dry-run)\n"
        << "  --allow-generic-fallback\n"
        << "                Allow the best-effort copy-and-rename fallback after a\n"
        << "                native handler fails, and on unrecognised filesystems\n"
        << "                (changes the inode; no contiguity guarantee)\n"
        << "  --force       Run even when a file is already at its ideal extent count\n"
        << "  --allow-solid-state\n"
        << "                Allow the generic copy-and-rename on SSD/NVMe/flash\n"
        << "                media (refused by default; native handlers warn and run)\n"
        << "  --recursive   Recurse into directories (default)\n"
        << "  --verbose     Enable verbose logging\n"
        << "  --help        Show this help and exit\n"
        << "  --version     Show the version and exit\n";
}

void handle_signal(int /*signum*/) {
    cancel_requested.store(true);
    // Restore the terminal if ncurses is up; cleanup_ncurses() is also
    // called on every exit path in main and is idempotent via the flag.
    if (g_ncurses_active) {
        endwin();
        g_ncurses_active = false;
    }
}
} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    bool check_mode = false;
    bool batch_mode = false;
    bool report_json = false;
    bool verbose = false;
    std::string target;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--check" || arg == "-c") {
            check_mode = true;
        } else if (arg == "--dry-run") {
            g_options.dry_run = true;
        } else if (arg == "--batch") {
            batch_mode = true;
        } else if (arg == "--report-json") {
            report_json = true;
        } else if (arg == "--allow-generic-fallback") {
            g_options.allow_generic_fallback = true;
        } else if (arg == "--force") {
            g_options.force = true;
        } else if (arg == "--allow-solid-state") {
            g_options.allow_solid_state = true;
        } else if (arg == "--recursive" || arg == "-r") {
            // Default behaviour for directories; accepted explicitly.
        } else if (arg == "--verbose" || arg == "-v") {
            verbose = true;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(std::cout, argv[0]);
            return 0;
        } else if (arg == "--version") {
            std::cout << kVersion << '\n';
            return 0;
        } else if (arg.size() > 2 && arg[0] == '-' && arg[1] == '-') {
            print_usage(std::cerr, argv[0]);
            return 2;
        } else if (arg.size() > 1 && arg[0] == '-') {
            print_usage(std::cerr, argv[0]);
            return 2;
        } else if (!target.empty()) {
            print_usage(std::cerr, argv[0]);
            return 2;
        } else {
            target = arg;
        }
    }
    if (target.empty()) {
        print_usage(std::cerr, argv[0]);
        return 2;
    }
    if (verbose) DefragCore::set_verbose(true);
    g_target = target;

    if (check_mode || batch_mode || g_options.dry_run) {
        return run_batch(fs::path(target), check_mode, report_json);
    }

    try {
        init_ncurses();
        create_windows();
        draw_header(target);
        update_ui(true);
        std::thread worker([&] {
            try {
                process_path_gui(fs::path(target));
            } catch (const std::exception& e) {
                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    ++state.failed;
                    state.last_failed = true;
                }
                set_status_failed(std::string("Error: ") + e.what(), target);
                DefragCore::log_error(e.what());
            }
            std::lock_guard<std::mutex> lock(state.mutex);
            state.done = true;
        });
        bool quit = false;
        while (!quit) {
            int ch = getch();
            if (ch == 'q' || ch == 'Q') {
                // Cancel: the worker stops after the current file finishes
                // and sets state.done; the loop below then exits.
                cancel_requested.store(true);
                set_status("Cancelling after current file...", g_target);
            } else if (ch == KEY_RESIZE) {
                if (recreate_windows()) {
                    draw_header(g_target);
                    update_ui(true);
                }
            }
            update_ui();
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if (state.done) quit = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        worker.join();
        update_ui(true);
        cleanup_ncurses();
        bool any_failed = false;
        bool cancelled = cancel_requested.load();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            any_failed = state.failed > 0;
        }
        return (any_failed || cancelled) ? 1 : 0;
    } catch (const std::exception& e) {
        cleanup_ncurses();
        std::cerr << e.what() << '\n';
        return 1;
    }
}
