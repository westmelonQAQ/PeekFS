#include "config.hpp"
#include "daemon.hpp"
#include "scanner.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace ff {

// ---- 静态成员 ------------------------------------------------------------

std::atomic<Daemon*> Daemon::instance_{nullptr};

// ---- 路径辅助函数 ---------------------------------------------------------

std::string Daemon::default_socket_path() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string dir = xdg ? xdg : "/tmp";
    return dir + "/peekfs.sock";
}

std::string Daemon::pid_file_path() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string dir = xdg ? xdg : "/tmp";
    return dir + "/peekfs.pid";
}

// ---- 信号处理 -------------------------------------------------------------

// 用 _exit 而非 exit：信号处理函数中不能调用非异步安全的函数（如 atexit
// 回调、C++ 析构），_exit 直接终止进程，由 cleanup() 负责资源释放。
void Daemon::handle_signal(int /*sig*/) {
    auto* self = instance_.load();
    if (self) self->cleanup();
    _exit(0);
}

// ---- 生命周期 -------------------------------------------------------------

Daemon::Daemon(const std::string& socket_path)
    : socket_path_(socket_path)
    , pid_path_(pid_file_path())
    , scanner_(std::make_unique<Scanner>())
    , index_(std::make_unique<Index>())
{
    const char* home = std::getenv("HOME");
    std::string stats_path = home ? std::string(home) + "/.local/share/flashfind"
                                  : "/tmp/flashfind";
    std::filesystem::create_directories(stats_path);
    watcher_ = std::make_unique<Watcher>(*index_, stats_path + "/stats.log");
}

Daemon::~Daemon() {
    cleanup();
}

int Daemon::run() {
    // 0. 检查是否已有 daemon 在运行
    if (check_running()) {
        std::cerr << "[daemon] Already running (pid file: " << pid_path_ << ")\n";
        return 1;
    }

    // 1. 立即 fork —— 父进程返回，子进程做所有工作
    pid_t pid = fork();
    if (pid < 0) {
        std::cerr << "[daemon] fork failed: " << std::strerror(errno) << "\n";
        return 1;
    }
    if (pid > 0) {
        is_parent_ = true;
        std::cout << "[daemon] Started (pid=" << pid << ")\n";
        return 0;
    }

    // ---- 子进程 ----

    // 成为会话组长，脱离终端
    setsid();
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    // 尽早写入 PID 文件
    write_pid();

    // 注册信号处理函数
    instance_ = this;
    std::signal(SIGTERM, handle_signal);
    std::signal(SIGINT,  handle_signal);
    std::signal(SIGHUP,  SIG_IGN);

    // 2. 加载配置
    const char* home = std::getenv("HOME");
    std::string config_path = home ? std::string(home) + "/.config/peekfs/config.toml"
                                   : "/tmp/flashfind-config.toml";
    Config::write_defaults(config_path);
    auto cfg = Config::load(config_path);
    scanner_->set_exclude_dirs(cfg.scan.exclude);
    watcher_->set_pin_dirs(cfg.watch.pin);
    watcher_->set_exclude_dirs(cfg.watch.exclude);
    watcher_->set_max_watches(cfg.watch.max_watches);
    std::cerr << "[daemon] Config loaded, scan-exclude="
              << cfg.scan.exclude.size()
              << " watch-pin=" << cfg.watch.pin.size()
              << " watch-exclude=" << cfg.watch.exclude.size() << "\n";

    // 3. 全量扫描
    std::cerr << "[daemon] Starting full scan...\n";
    auto entries = scanner_->scan_all();
    std::cerr << "[daemon] Scanned " << entries.size() << " files\n";

    // 3. 种子目录 + 构建索引
    watcher_->seed_directories(entries);
    index_->build(std::move(entries));
    std::cerr << "[daemon] Index built: " << index_->size() << " entries\n";

    // 4. 启动 watcher 线程
    watcher_->start();

    // 5. 设置 socket 并接受客户端连接
    setup_socket();
    accept_loop();

    return 0;
}

// ---- PID 文件管理 ---------------------------------------------------------

bool Daemon::check_running() {
    std::ifstream pf(pid_path_);
    if (!pf.is_open()) return false;

    pid_t old_pid = 0;
    pf >> old_pid;
    if (old_pid <= 0) return false;

    // 检查进程是否仍存活（kill 信号 0 不发送信号，只检测）
    // kill(pid, 0): 不发信号，只检查进程存在。0=存活，ESRCH=不存在，
    // 其他 errno（如 EPERM）说明进程在但无权发信号 → 也视为存活。
    if (kill(old_pid, 0) == 0 || errno != ESRCH) {
        return true;
    }

    // 过期的 PID 文件 —— 删除它
    std::cerr << "[daemon] Removing stale PID file\n";
    remove_pid();
    return false;
}

void Daemon::write_pid() {
    std::ofstream pf(pid_path_);
    if (pf) pf << getpid() << "\n";
}

void Daemon::remove_pid() {
    unlink(pid_path_.c_str());
}

// ---- Socket 设置 ----------------------------------------------------------

void Daemon::setup_socket() {
    unlink(socket_path_.c_str());

    server_fd_ = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd_ < 0) {
        std::cerr << "[daemon] socket() failed: " << std::strerror(errno) << "\n";
        std::exit(1);
    }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr),
             sizeof(addr)) < 0) {
        std::cerr << "[daemon] bind() failed: " << std::strerror(errno) << "\n";
        std::exit(1);
    }

    if (listen(server_fd_, 8) < 0) {
        std::cerr << "[daemon] listen() failed: " << std::strerror(errno) << "\n";
        std::exit(1);
    }

    std::cerr << "[daemon] Listening on " << socket_path_ << "\n";
}

// ---- 接受连接循环（每个客户端一个线程）------------------------------------

void Daemon::accept_loop() {
    while (true) {
        int client_fd = accept(server_fd_, nullptr, nullptr);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            std::cerr << "[daemon] accept() failed: " << std::strerror(errno) << "\n";
            break;
        }
        // 每个客户端在独立线程中处理（分离线程 —— 执行完自动回收）
        std::thread([this, client_fd]() {
            handle_client(client_fd);
            close(client_fd);
        }).detach();
    }
}

// ---- 客户端处理 -----------------------------------------------------------

void Daemon::handle_client(int client_fd) {
    FILE* stream = fdopen(client_fd, "r+");
    if (!stream) return;

    char* line_buf = nullptr;
    size_t line_cap = 0;

    while (true) {
        ssize_t len = getline(&line_buf, &line_cap, stream);
        if (len <= 0) break;

        std::string line(line_buf, len);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        if (line.empty()) continue;

        if (line == "QUIT") {
            break;
        }
        else if (line == "UPDATE") {
            if (update_in_progress_.exchange(true)) {
                fprintf(stream, "FLASHFIND/1 BUSY\n");
                fflush(stream);
            } else {
                fprintf(stream, "FLASHFIND/1 OK\n");
                fflush(stream);
                // 后台线程执行全扫+建索引，客户端立刻返回。
                // 捕获裸指针安全：Daemon 对象在 main() 中不会提前销毁。
                auto* scanner = scanner_.get();
                auto* index   = index_.get();
                auto* watcher = watcher_.get();
                auto* flag    = &update_in_progress_;
                std::thread([scanner, index, watcher, flag]() {
                    auto entries = scanner->scan_all();
                    watcher->seed_directories(entries);
                    index->build(std::move(entries));
                    flag->store(false);
                }).detach();
            }
        }
        else if (line == "STATS") {
            auto stats = watcher_->get_stats();
            fprintf(stream,
                    "FLASHFIND/1\n"
                    "watch_count=%zu\n"
                    "watch_max=%zu\n"
                    "with_watch=%zu\n"
                    "without_watch=%zu\n"
                    "dirty=%s\n"
                    "events_processed=%lu\n"
                    "index_size=%zu\n"
                    "END\n",
                    stats.watch_count, stats.watch_max,
                    stats.with_watch, stats.without_watch,
                    stats.dirty ? "true" : "false",
                    static_cast<unsigned long>(stats.events_processed),
                    stats.index_size);
            fflush(stream);
        }
        else if (line.rfind("SEARCH ", 0) == 0) {
            // Format: SEARCH <query> [SORT <col> <asc|desc>]
            std::string rest = line.substr(7);
            std::string query = rest, sort_col;
            bool sort_asc = true;
            auto pos = rest.rfind(" SORT ");
            if (pos != std::string::npos) {
                std::string sort_args = rest.substr(pos + 6);
                auto sp = sort_args.find(' ');
                if (sp != std::string::npos) {
                    std::string col = sort_args.substr(0, sp);
                    // Validate: only accept known column names
                    if (col == "name" || col == "size" || col == "time") {
                        query = rest.substr(0, pos);
                        sort_col = col;
                        sort_asc = (sort_args.substr(sp + 1) == "asc");
                    }
                    // else: "SORT" was part of the user's query — ignore
                }
            }
            auto results = index_->search(query);
            for (const auto& r : results) watcher_->on_search_hit(r.fullpath);
            // Sort: files before dirs, then by selected dimension
            // (skip name asc — search() already returns filename-sorted results)
            if (sort_col == "time")
                std::sort(results.begin(), results.end(), [sort_asc](auto& a, auto& b) {
                    if (a.is_dir != b.is_dir) return a.is_dir < b.is_dir;
                    return sort_asc ? a.mtime < b.mtime : a.mtime > b.mtime; });
            else if (sort_col == "size")
                std::sort(results.begin(), results.end(), [sort_asc](auto& a, auto& b) {
                    if (a.is_dir != b.is_dir) return a.is_dir < b.is_dir;
                    return sort_asc ? a.size < b.size : a.size > b.size; });
            else if (sort_col == "name")
                std::sort(results.begin(), results.end(), [sort_asc](auto& a, auto& b) {
                    if (a.is_dir != b.is_dir) return a.is_dir < b.is_dir;
                    int c = ci_compare(a.filename, b.filename);
                    return sort_asc ? c < 0 : c > 0; });
            fprintf(stream, "FLASHFIND/1\n");
            send_results(stream, results);
        }
        else if (line.rfind("PREFIX ", 0) == 0) {
            // Format: PREFIX <word> [SORT <col> <asc|desc>]
            std::string rest = line.substr(7);
            std::string prefix = rest, sort_col;
            bool sort_asc = true;
            auto pos = rest.rfind(" SORT ");
            if (pos != std::string::npos) {
                std::string sort_args = rest.substr(pos + 6);
                auto sp = sort_args.find(' ');
                if (sp != std::string::npos) {
                    std::string col = sort_args.substr(0, sp);
                    if (col == "name" || col == "size" || col == "time") {
                        prefix = rest.substr(0, pos);
                        sort_col = col;
                        sort_asc = (sort_args.substr(sp + 1) == "asc");
                    }
                }
            }
            auto results = index_->search_prefix(prefix);
            for (const auto& r : results) watcher_->on_search_hit(r.fullpath);
            if (sort_col == "time")
                std::sort(results.begin(), results.end(), [sort_asc](auto& a, auto& b) {
                    return sort_asc ? a.mtime < b.mtime : a.mtime > b.mtime; });
            else if (sort_col == "size")
                std::sort(results.begin(), results.end(), [sort_asc](auto& a, auto& b) {
                    return sort_asc ? a.size < b.size : a.size > b.size; });
            else if (sort_col == "name" && !sort_asc)
                std::sort(results.begin(), results.end(), [](auto& a, auto& b) {
                    return ci_compare(a.filename, b.filename) > 0; });
            fprintf(stream, "FLASHFIND/1\n");
            send_results(stream, results);
        }
    }

    free(line_buf);
    fclose(stream);
}

void Daemon::send_results(FILE* stream, const std::vector<FileEntry>& results,
                          size_t limit) {
    size_t total = results.size();
    size_t shown = (limit > 0 && total > limit) ? limit : total;
    for (size_t i = 0; i < shown; i++) {
        const auto& r = results[i];
        fprintf(stream, "%s\t%ju\t%ld\n", r.fullpath.c_str(),
                static_cast<std::uintmax_t>(r.size),
                static_cast<long>(r.mtime));
    }
    if (limit > 0 && total > limit)
        fprintf(stream, "END %zu/%zu\n", shown, total);
    else
        fprintf(stream, "END %zu\n", total);
    fflush(stream);
}

// ---- 清理 -----------------------------------------------------------------

void Daemon::cleanup() {
    if (is_parent_) return;  // 父进程在 fork 后退出，不清理子进程资源

    if (watcher_) watcher_->stop();

    // 只清理自己创建的资源：socket 仅当 server_fd_>=0（子进程创建），
    // PID 文件仅当内容匹配当前 PID（防止误删其他 daemon 的文件）
    if (server_fd_ >= 0) {
        close(server_fd_);
        server_fd_ = -1;
        unlink(socket_path_.c_str());   // 删除我们创建的 socket 文件
    }

    // 只在 PID 文件中存储的是当前进程 PID 时才删除（避免误删其他 daemon 的）
    std::ifstream pf(pid_path_);
    if (pf.is_open()) {
        pid_t stored_pid = 0;
        pf >> stored_pid;
        if (stored_pid == getpid()) {
            remove_pid();
        }
    }
}

} // namespace ff