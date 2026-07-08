#pragma once

#include "index.hpp"
#include "scanner.hpp"
#include "watcher.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace ff {

/// 后台守护进程 —— 持有索引，通过 Unix 域套接字接受客户端连接。
///
/// 协议（换行符分隔）：
///   客户端 → Daemon           Daemon → 客户端
///   ──────────────────       ──────────────────
///   SEARCH <kw> [SORT c d]   FLASHFIND/1\n 结果行\nEND N[/TOTAL]\n
///   PREFIX <w> [SORT c d]    同上
///   UPDATE\n                 FLASHFIND/1 OK\n（后台异步执行）
///   STATS\n                  key=value 行\nEND\n
///   QUIT\n                   （连接关闭）
///
/// SORT 参数可选的 col 为 name|size|time，dir 为 asc|desc。
/// 只有 col 值合法时才生效，避免用户查询中碰巧含 "SORT" 被误解析。
class Daemon {
public:
    explicit Daemon(const std::string& socket_path = default_socket_path());
    ~Daemon();

    /// 完整生命周期。成功返回 0，已有 daemon 在运行时返回非零。
    int run();

    /// 默认 Unix socket 路径（$XDG_RUNTIME_DIR/peekfs.sock 或 /tmp）。
    static std::string default_socket_path();
    /// PID 文件路径（与 socket 同目录）。
    static std::string pid_file_path();

    /// 信号处理函数 —— run() 中注册，静态方法供外部信号调用。
    static void handle_signal(int sig);

private:
    void setup_socket();                           // 创建并绑定 Unix socket
    void accept_loop();                            // 主循环，每客户端一个线程
    void handle_client(int client_fd);             // 解析协议并处理请求
    void send_results(FILE* stream,
                      const std::vector<FileEntry>& results,
                      size_t limit = 1000);        // 0=unlimited
    void cleanup();                                // 关闭 socket、清理 PID 文件
    bool check_running();                          // 检查 PID 文件中的进程是否存活
    void write_pid();                              // 写入当前进程 PID
    void remove_pid();                             // 删除 PID 文件

    std::string socket_path_;
    std::string pid_path_;
    int server_fd_ = -1;
    /// fork 后父进程为 true，跳过 cleanup（资源属于子进程）
    bool is_parent_ = false;

    std::unique_ptr<Scanner> scanner_;
    std::unique_ptr<Index>    index_;
    std::unique_ptr<Watcher>  watcher_;
    /// 防止并发 UPDATE
    std::atomic<bool>         update_in_progress_{false};

    /// 单例指针，供信号处理函数找到当前 Daemon 实例
    static std::atomic<Daemon*> instance_;
};

} // namespace ff
