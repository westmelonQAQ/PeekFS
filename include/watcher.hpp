#pragma once

#include "index.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ff {

/// 每个被扫描目录的运行时元数据。
///
/// 锁序约定：始终先锁 Watcher::mutex_，再锁 Index::mutex_。
/// 绝不在持 Index 锁的情况下去锁 Watcher。
struct DirMeta {
    std::string path;           // 目录绝对路径
    bool has_watch = false;     // 当前是否持有 inotify watch
    int  watch_fd = -1;         // inotify watch 描述符，-1 表示未监听

    // 分层排序的三个维度
    /// 重要性分组：0=用户空间且近期修改，1=用户空间或近期修改，2=其他
    int    importance_group = 2;
    size_t file_count       = 0;  // 该目录下直属文件数
    int    heat             = 0;  // 搜索热度，累积后按 0.95/5min 衰减

    time_t dir_mtime = 0;   // 目录自身的 mtime（种子阶段 stat 一次）

    time_t last_change = 0; // 最后一次 inotify 事件时间
    time_t last_hit    = 0; // 最后一次被搜索命中的时间
    time_t last_scan   = 0; // 最后一次 mtime diff 检查的时间

    /// 热度分组：2=hot（≥10），1=warm（≥3），0=cold
    int heat_group() const { return heat >= 10 ? 2 : heat >= 3 ? 1 : 0; }
};

/// 实时更新引擎 —— 双态（有 watch / 没 watch）+ 分层排序分配 watch。
///
/// 三层保鲜：
///   1. inotify — 有 watch 的目录实时接收事件
///   2. mtime 轮询 — 无 watch 的目录每 1h 全覆盖一次，mtime 变才 diff
///   3. fs --update — 手动全量重扫（daemon 后台线程执行）
class Watcher {
public:
    struct Stats {
        size_t watch_count = 0, watch_max = 0;
        size_t with_watch = 0, without_watch = 0;
        uint64_t events_processed = 0;
        double last_diff_duration_sec = 0;
        size_t index_size = 0;
        bool dirty = false;       // inotify 队列溢出标志
    };

    explicit Watcher(Index& index, const std::string& stats_path = {});
    ~Watcher();

    Watcher(const Watcher&) = delete;
    Watcher& operator=(const Watcher&) = delete;

    /// 用全量扫描结果初始化目录元数据（建索引后调用一次）。
    void seed_directories(const std::vector<FileEntry>& all_entries);
    void start();
    void stop();

    /// 设定始终分配 watch / 永不分配 watch 的目录名（basename 匹配）。
    void set_pin_dirs(const std::vector<std::string>& dirs) {
        pin_dirs_ = std::unordered_set<std::string>(dirs.begin(), dirs.end());
    }
    void set_exclude_dirs(const std::vector<std::string>& dirs) {
        watch_exclude_ = std::unordered_set<std::string>(dirs.begin(), dirs.end());
    }
    /// 设定 watch 上限。0 表示自动从 /proc 读取系统值。
    void set_max_watches(size_t n) { max_watches_ = n; }

    /// 搜索命中回调 —— 触发热度累积和祖先传播。
    void on_search_hit(const std::string& fullpath);

    Stats get_stats() const;

private:
    void run();                          // 主循环：select(inotify) + 定时任务
    void process_events();               // 读取并处理 inotify 事件
    void periodic_poll();                // mtime 轮询无 watch 目录（分 6 批）
    void adjust_watches();               // 按分层排序重新分配 watch
    void diff_and_update(DirMeta& dm);   // 列目录、diff 增删
    void add_watch(const std::string& dir_path);
    void remove_watch(const std::string& dir_path);
    /// 祖先链热度传播：目标 100% → 父 50% → 祖父 25%，不传播兄弟。
    void propagate_heat(const std::string& dir, int amount);
    void add_heat(const std::string& dir, int amount);
    void decay_heat();                   // 每 5min 所有目录热度 ×0.95
    void log_event(const std::string& dir, const std::string& action,
                   const std::string& reason);

    /// 根据路径和 mtime 计算重要性分组。
    static int classify_importance(const std::string& path, time_t dir_mtime);
    /// 取父目录路径，根路径返回空串。
    static std::string parent_path(const std::string& path);

    size_t watch_limit() const;        // 分配上限：max_watches × 80%
    size_t system_watch_max() const;   // 系统/配置上限：100%

    Index& index_;
    std::string stats_path_;            // 诊断日志路径（~/.local/share/peekfs/stats.log）

    int inotify_fd_ = -1;
    mutable std::mutex mutex_;          // 保护 dirs_ 和 wd_to_path_
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> dirty_{false};    // IN_Q_OVERFLOW 触发，下次立即轮询

    std::unordered_map<std::string, DirMeta> dirs_;   // 所有已知目录
    std::unordered_map<int, std::string> wd_to_path_; // watch 描述符 → 路径
    std::unordered_set<std::string> pin_dirs_;        // 始终监控的目录名
    std::unordered_set<std::string> watch_exclude_;   // 永不监控的目录名
    size_t max_watches_ = 0;                           // 0 = 自动探测

    // 定时任务时间点
    std::chrono::steady_clock::time_point last_poll_;   // mtime 轮询
    std::chrono::steady_clock::time_point last_adjust_; // watch 重分配
    std::chrono::steady_clock::time_point last_decay_;  // 热度衰减

    uint64_t events_processed_{0};
    double last_diff_duration_sec_{0};  // 最近一次 diff 耗时
};

} // namespace ff
