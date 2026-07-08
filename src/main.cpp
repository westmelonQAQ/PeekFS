#include "config.hpp"
#include "daemon.hpp"
#include "index.hpp"
#include "scanner.hpp"
#include "tui.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {

// ---- Types -----------------------------------------------------------------

enum class SortBy { NONE, NAME, SIZE, TIME };
enum class SortDir { ASC, DESC };

struct FilterOptions {
    std::vector<std::string> types;       // --type cpp,py,h
    time_t since  = 0;                    // --since 1h
    time_t before = 0;                    // --before 2025-01-01
    uintmax_t larger  = 0;               // --larger 10M
    uintmax_t smaller = 0;               // --smaller 1K
    SortBy sort   = SortBy::NONE;
    SortDir dir   = SortDir::ASC;
    std::vector<std::string> exclude;     // --exclude dir1,dir2
    std::string only_path;                // --only
};

// ---- Helpers ----------------------------------------------------------------

static time_t now_ts() { return std::time(nullptr); }

/// Parse a time duration like "1h", "30m", "2d", "90s". Returns 0 on error.
static time_t parse_duration(const std::string& s) {
    if (s.empty()) return 0;
    char* end = nullptr;
    long val = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || val < 0) return 0;
    std::string unit(end);
    if (unit == "s")      return val;
    if (unit == "m")      return val * 60;
    if (unit == "h")      return val * 3600;
    if (unit == "d")      return val * 86400;
    return 0;  // unknown unit
}

/// Parse a date string "2025-01-01" or fallback to duration. Returns 0 on error.
static time_t parse_time(const std::string& s) {
    if (s.empty()) return 0;
    // Try duration first
    auto d = parse_duration(s);
    if (d > 0) return now_ts() - d;
    // Try ISO date: YYYY-MM-DD
    struct tm tm{};
    if (::strptime(s.c_str(), "%Y-%m-%d", &tm) != nullptr) {
        return std::mktime(&tm);
    }
    return 0;
}

/// Parse a size string like "10M", "1G", "500K". Returns 0 on error.
static uintmax_t parse_size(const std::string& s) {
    if (s.empty()) return 0;
    char* end = nullptr;
    double val = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || val < 0) return 0;
    std::string unit(end);
    uintmax_t mult = 1;
    if (unit == "K" || unit == "k") mult = 1024ULL;
    else if (unit == "M" || unit == "m") mult = 1024ULL * 1024;
    else if (unit == "G" || unit == "g") mult = 1024ULL * 1024 * 1024;
    else if (!unit.empty()) return 0;  // unknown unit
    return static_cast<uintmax_t>(val * mult);
}

/// Split comma-separated string. "cpp,py,h" → {"cpp", "py", "h"}.
static std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    size_t b = 0;
    while (b < s.size()) {
        auto e = s.find(',', b);
        if (e == std::string::npos) e = s.size();
        out.push_back(s.substr(b, e - b));
        b = e + 1;
    }
    return out;
}

/// Get file extension (without dot, lowercased). "main.cpp" → "cpp".
static std::string file_ext(const std::string& name) {
    auto dot = name.rfind('.');
    if (dot == std::string::npos || dot == name.size() - 1) return {};
    std::string ext = name.substr(dot + 1);
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

/// Apply filters and sorting to result list.
static void apply_filters(std::vector<ff::FileEntry>& results,
                          const FilterOptions& opts) {
    // --type
    if (!opts.types.empty()) {
        results.erase(std::remove_if(results.begin(), results.end(),
            [&](const ff::FileEntry& e) {
                auto ext = file_ext(e.filename);
                return std::find(opts.types.begin(), opts.types.end(), ext)
                       == opts.types.end();
            }), results.end());
    }

    // --since (modified after this time)
    if (opts.since > 0) {
        results.erase(std::remove_if(results.begin(), results.end(),
            [&](const ff::FileEntry& e) { return e.mtime < opts.since; }),
            results.end());
    }

    // --before (modified before this time)
    if (opts.before > 0) {
        results.erase(std::remove_if(results.begin(), results.end(),
            [&](const ff::FileEntry& e) { return e.mtime > opts.before; }),
            results.end());
    }

    // --larger
    if (opts.larger > 0) {
        results.erase(std::remove_if(results.begin(), results.end(),
            [&](const ff::FileEntry& e) { return e.size < opts.larger; }),
            results.end());
    }

    // --smaller
    if (opts.smaller > 0) {
        results.erase(std::remove_if(results.begin(), results.end(),
            [&](const ff::FileEntry& e) { return e.size > opts.smaller; }),
            results.end());
    }

    // --sort
    switch (opts.sort) {
    case SortBy::NAME:
        std::sort(results.begin(), results.end(),
            [&](const ff::FileEntry& a, const ff::FileEntry& b) {
                int cmp = ff::ci_compare(a.filename, b.filename);
                return opts.dir == SortDir::ASC ? cmp < 0 : cmp > 0;
            });
        break;
    case SortBy::SIZE:
        std::sort(results.begin(), results.end(),
            [&](const ff::FileEntry& a, const ff::FileEntry& b) {
                return opts.dir == SortDir::ASC ? a.size < b.size : a.size > b.size;
            });
        break;
    case SortBy::TIME:
        std::sort(results.begin(), results.end(),
            [&](const ff::FileEntry& a, const ff::FileEntry& b) {
                return opts.dir == SortDir::ASC ? a.mtime < b.mtime
                                                : a.mtime > b.mtime;
            });
        break;
    case SortBy::NONE:
        break;
    }
}

// ---- Client communication --------------------------------------------------

static std::string socket_path() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    return (xdg ? xdg : "/tmp") + std::string("/peekfs.sock");
}

/// 确保 daemon 在运行。连不上就自动拉起，等待 socket 就绪。
static bool ensure_daemon() {
    // 先试连一次
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::string path = socket_path();
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            close(fd); return true;  // 已经在运行
        }
        close(fd);
    }

    // 拉起 daemon：fork 自己并以 --daemon 运行
    std::cerr << "[info] Daemon not running, starting...\n";
    std::string self = std::filesystem::read_symlink("/proc/self/exe");
    pid_t pid = fork();
    if (pid < 0) { std::cerr << "fork failed\n"; return false; }
    if (pid == 0) {
        // 子进程：关闭 stdio + stderr，不干扰前端显示
        close(STDIN_FILENO); close(STDOUT_FILENO); close(STDERR_FILENO);
        execl(self.c_str(), self.c_str(), "--daemon", (char*)nullptr);
        _exit(1);
    }

    // 等待 socket 就绪（最多 10 秒）
    for (int i = 0; i < 40; i++) {
        usleep(250000);  // 250ms
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::string path = socket_path();
            std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
            if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
                close(fd); return true;
            }
            close(fd);
        }
    }
    std::cerr << "[warn] Daemon did not start within 10s\n";
    return false;
}

static int connect_to_daemon() {
    std::string path = socket_path();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "Cannot connect to daemon at " << path
                  << "\nRun 'ff --daemon' first.\n";
        close(fd);
        return -1;
    }
    struct timeval tv{5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

static std::vector<ff::FileEntry> daemon_query(const std::string& cmd) {
    std::vector<ff::FileEntry> results;
    int fd = connect_to_daemon();
    if (fd < 0) return results;

    FILE* stream = fdopen(fd, "r+");
    if (!stream) { close(fd); return results; }

    std::string msg = cmd + '\n';
    fputs(msg.c_str(), stream);
    fflush(stream);

    char* line_buf = nullptr;
    size_t line_cap = 0;
    ssize_t len = getline(&line_buf, &line_cap, stream);
    if (len <= 0) { free(line_buf); fclose(stream); return results; }

    std::string header(line_buf, len);
    if (header.rfind("FLASHFIND/", 0) == 0)
        len = getline(&line_buf, &line_cap, stream);

    while (len > 0) {
        std::string line(line_buf, len);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        if (line.empty()) { len = getline(&line_buf, &line_cap, stream); continue; }
        if (line.rfind("END ", 0) == 0) break;  // "END N" or "END 1000/50000"

        auto tab1 = line.find('\t');
        auto tab2 = line.find('\t', tab1 + 1);
        if (tab1 == std::string::npos) {
            len = getline(&line_buf, &line_cap, stream); continue;
        }

        std::string fullpath = line.substr(0, tab1);
        uintmax_t size = (tab2 != std::string::npos)
            ? std::stoull(line.substr(tab1 + 1, tab2 - tab1 - 1))
            : std::stoull(line.substr(tab1 + 1));
        time_t mtime = (tab2 != std::string::npos)
            ? static_cast<time_t>(std::stoll(line.substr(tab2 + 1))) : 0;

        auto slash = fullpath.rfind('/');
        std::string fname = (slash != std::string::npos)
            ? fullpath.substr(slash + 1) : fullpath;

        results.emplace_back(std::move(fname), std::move(fullpath), size, mtime);
        len = getline(&line_buf, &line_cap, stream);
    }
    free(line_buf);
    fclose(stream);
    return results;
}

// ---- Output helpers ---------------------------------------------------------

void print_results(const std::vector<ff::FileEntry>& results, double elapsed_ms) {
    if (results.empty()) {
        std::cout << "No results found.\n";
        return;
    }
    std::cout << results.size() << " results"
              << " (" << std::fixed << std::setprecision(2) << elapsed_ms << "ms)\n";
    for (const auto& r : results) {
        std::cout << r.fullpath;
        if (r.is_dir) std::cout << "/";
        if (r.size > 0 && !r.is_dir) {
            std::cout << "  [" << r.size;
            if (r.size >= 1024) std::cout << " / " << (r.size >> 10) << "K";
            std::cout << "]";
        }
        std::cout << "\n";
    }
}

// ---- Standalone -------------------------------------------------------------

void standalone(const FilterOptions& opts, const std::string& query,
                bool prefix_mode) {
    const char* home = std::getenv("HOME");
    std::string cfg_path = home ? std::string(home) + "/.config/peekfs/config.toml"
                                : "/tmp/flashfind-config.toml";
    auto cfg = ff::Config::load(cfg_path);
    // Merge CLI excludes with config excludes
    auto exclude = cfg.scan.exclude;
    exclude.insert(exclude.end(), opts.exclude.begin(), opts.exclude.end());

    auto t0 = std::chrono::steady_clock::now();

    ff::Scanner scanner;
    scanner.set_exclude_dirs(exclude);
    auto entries = opts.only_path.empty()
        ? scanner.scan_all()
        : scanner.scan(opts.only_path);

    auto t1 = std::chrono::steady_clock::now();
    std::cerr << "[info] Scanned " << entries.size() << " files in "
              << std::fixed << std::setprecision(2)
              << std::chrono::duration<double>(t1 - t0).count() << "s\n";
    if (entries.empty()) { std::cerr << "[warn] No files found.\n"; return; }

    ff::Index index;
    index.build(std::move(entries));
    auto t2 = std::chrono::steady_clock::now();

    auto results = prefix_mode
        ? index.search_prefix(query)
        : index.search(query);

    apply_filters(results, opts);

    auto t3 = std::chrono::steady_clock::now();
    print_results(results,
                  std::chrono::duration<double, std::milli>(t3 - t2).count());
}

void print_usage(const char* prog) {
    std::cout << "PeekFS — instant file search\n\n"
              << "Usage: " << prog << " [options] <keyword>...\n\n"
              << "Options:\n"
              << "  --type cpp,py     Filter by extension\n"
              << "  --since 1h        Modified after (s/m/h/d or YYYY-MM-DD)\n"
              << "  --before 2d       Modified before\n"
              << "  --larger 10M      Larger than size (K/M/G)\n"
              << "  --smaller 1K      Smaller than size\n"
              << "  --sort name|size|time[:desc]\n"
              << "  --exclude dir1    Additional dirs to skip\n"
              << "  --prefix          Prefix search (binary, faster)\n"
              << "  --only <path>     Scan single dir (standalone)\n"
              << "  --daemon          Start background daemon\n"
              << "  --update          Rescan filesystem\n"
              << "  --stats           Show daemon status\n"
              << "  --help            This message\n"
              << "\nExamples:\n"
              << "  fs main.cpp\n"
              << "  fs --type cpp,h --since 1h --sort time:desc\n"
              << "  fs --larger 100M --sort size\n";
}

} // anonymous namespace

// ---- main -------------------------------------------------------------------

int main(int argc, char* argv[]) {
    FilterOptions opts;
    bool prefix_mode = false, daemon_mode = false, update_mode = false;
    bool stats_mode = false, standalone_mode = false, tui_mode = false;
    std::string query, sort_str;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]); return 0;
        } else if (arg == "--prefix" || arg == "-p") {
            prefix_mode = true;
        } else if (arg == "--daemon" || arg == "-d") {
            daemon_mode = true;
        } else if (arg == "--update" || arg == "-u") {
            update_mode = true;
        } else if (arg == "--stats" || arg == "-s") {
            stats_mode = true;
        } else if (arg == "--only" || arg == "-o") {
            if (i + 1 < argc) { opts.only_path = argv[++i]; standalone_mode = true; }
        } else if (arg == "--type" && i + 1 < argc) {
            opts.types = split_csv(argv[++i]);
        } else if (arg == "--since" && i + 1 < argc) {
            opts.since = parse_time(argv[++i]);
        } else if (arg == "--before" && i + 1 < argc) {
            opts.before = parse_time(argv[++i]);
        } else if (arg == "--larger" && i + 1 < argc) {
            opts.larger = parse_size(argv[++i]);
        } else if (arg == "--smaller" && i + 1 < argc) {
            opts.smaller = parse_size(argv[++i]);
        } else if (arg == "--sort" && i + 1 < argc) {
            sort_str = argv[++i];
        } else if (arg == "--tui") {
            tui_mode = true;
        } else if (arg == "--exclude" && i + 1 < argc) {
            opts.exclude = split_csv(argv[++i]);
        } else {
            if (!query.empty()) query += ' ';
            query += arg;
        }
    }

    // Parse --sort value
    if (!sort_str.empty()) {
        auto colon = sort_str.find(':');
        std::string key = (colon != std::string::npos) ? sort_str.substr(0, colon) : sort_str;
        std::string dir = (colon != std::string::npos) ? sort_str.substr(colon + 1) : "asc";
        if (key == "name") opts.sort = SortBy::NAME;
        else if (key == "size") opts.sort = SortBy::SIZE;
        else if (key == "time") opts.sort = SortBy::TIME;
        opts.dir = (dir == "desc") ? SortDir::DESC : SortDir::ASC;
    }

    // --tui 或无参启动 → 进入 TUI（无参时自动回退到 TUI 而非打印帮助）
    if (tui_mode || (query.empty() && !daemon_mode && !stats_mode
                     && !update_mode && opts.only_path.empty())) {
        return ff::run_tui(opts.only_path);
    }

    // --daemon → 直接在当前进程中运行 Daemon（不再 exec ffd）
    if (daemon_mode) {
        ff::Daemon daemon;
        return daemon.run();
    }

    // --stats
    if (stats_mode) {
        if (!ensure_daemon()) return 1;
        int fd = connect_to_daemon(); if (fd < 0) return 1;
        FILE* s = fdopen(fd, "r+"); fputs("STATS\n", s); fflush(s);
        char* lb = nullptr; size_t lc = 0;
        while (getline(&lb, &lc, s) > 0) {
            std::string l(lb);
            if (l.rfind("END", 0) == 0) break;
            std::cout << l;
        }
        free(lb); fclose(s);
        return 0;
    }

    // --update
    if (update_mode && query.empty()) {
        if (!ensure_daemon()) return 1;
        int fd = connect_to_daemon(); if (fd < 0) return 1;
        FILE* s = fdopen(fd, "r+"); fputs("UPDATE\n", s); fflush(s);
        char* lb = nullptr; size_t lc = 0;
        getline(&lb, &lc, s);
        std::string resp(lb ? lb : "");
        std::cout << (resp.find("OK") != std::string::npos ? "Index updated.\n" : resp);
        free(lb); fclose(s);
        return 0;
    }

    // --only (standalone)
    if (standalone_mode || !opts.only_path.empty()) {
        if (query.empty()) { print_usage(argv[0]); return 1; }
        standalone(opts, query, prefix_mode);
        return 0;
    }

    // Default: search via daemon（自动拉起 daemon 如果没在运行）
    if (query.empty()) { print_usage(argv[0]); return 1; }
    if (!ensure_daemon()) return 1;

    auto t0 = std::chrono::steady_clock::now();
    std::string cmd = prefix_mode ? "PREFIX " + query : "SEARCH " + query;
    if (!prefix_mode && !sort_str.empty()) {
        const char* col = nullptr;
        switch (opts.sort) {
        case SortBy::NAME: col = "name"; break;
        case SortBy::SIZE: col = "size"; break;
        case SortBy::TIME: col = "time"; break;
        default: break;
        }
        if (col) {
            cmd += " SORT " + std::string(col) + " "
                 + (opts.dir == SortDir::ASC ? "asc" : "desc");
        }
    }
    auto results = daemon_query(cmd);
    apply_filters(results, opts);
    auto t1 = std::chrono::steady_clock::now();
    print_results(results,
                  std::chrono::duration<double, std::milli>(t1 - t0).count());
    return 0;
}
