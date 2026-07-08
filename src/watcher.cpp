#include "watcher.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

namespace ff {

// ---- Constants --------------------------------------------------------------

/// 分配上限：max_watches × 80%。未配置（0）则读 /proc 回退 8192。
size_t Watcher::watch_limit() const {
    if (max_watches_ > 0) return max_watches_ * 8 / 10;
    std::ifstream f("/proc/sys/fs/inotify/max_user_watches");
    size_t n = 8192;
    if (f >> n) return n * 8 / 10;
    return 8192 * 8 / 10;
}
/// 系统/配置上限：100%，给 stats 展示用。
size_t Watcher::system_watch_max() const {
    if (max_watches_ > 0) return max_watches_;
    std::ifstream f("/proc/sys/fs/inotify/max_user_watches");
    size_t n = 8192;
    if (f >> n) return n;
    return 8192;
}
static constexpr int    POLL_SEC      = 600;   // mtime poll: 10 min
static constexpr int    ADJUST_SEC    = 60;    // watch reassign: 1 min
static constexpr int    DECAY_SEC     = 300;   // heat decay: 5 min
static constexpr double DECAY_FACTOR  = 0.95;  // hot retains ~30 min, ~3 h to cold
static constexpr int    HEAT_PER_HIT  = 3;     // base heat per search hit
static constexpr int    IMPORTANCE_MODIFIED_DAYS = 7;  // recently-modified window

// ---- Helpers ----------------------------------------------------------------

static time_t now_ts() { return std::time(nullptr); }

static std::vector<std::string> list_dir(const std::string& dir_path) {
    std::vector<std::string> names;
    DIR* dp = opendir(dir_path.c_str());
    if (!dp) return names;
    struct dirent* de;
    while ((de = readdir(dp)) != nullptr) {
        if (de->d_name[0] == '.'
            && (de->d_name[1] == '\0'
                || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
            continue;
        names.push_back(de->d_name);
    }
    closedir(dp);
    return names;
}

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        default:   out += c;
        }
    }
    return out;
}

std::string Watcher::parent_path(const std::string& path) {
    auto slash = path.rfind('/');
    if (slash == std::string::npos || slash == 0) return {};
    return path.substr(0, slash);
}

int Watcher::classify_importance(const std::string& path, time_t dir_mtime) {
    bool is_user = path.rfind("/home/", 0) == 0 || path.rfind("/root/", 0) == 0;
    bool recent  = dir_mtime > 0
                && (now_ts() - dir_mtime) < IMPORTANCE_MODIFIED_DAYS * 86400;

    if (is_user && recent)  return 0;
    if (is_user || recent)  return 1;
    return 2;
}

// ---- Watcher ----------------------------------------------------------------

Watcher::Watcher(Index& index, const std::string& stats_path)
    : index_(index), stats_path_(stats_path)
{
    inotify_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd_ < 0)
        std::cerr << "[watcher] inotify_init1 failed: " << std::strerror(errno) << "\n";
}

Watcher::~Watcher() { stop(); if (inotify_fd_ >= 0) close(inotify_fd_); }

// ---- Seeding ----------------------------------------------------------------

void Watcher::seed_directories(const std::vector<FileEntry>& all_entries) {
    std::lock_guard lock(mutex_);
    for (const auto& e : all_entries) {
        auto slash = e.fullpath.rfind('/');
        if (slash == std::string::npos) continue;
        std::string dir = e.fullpath.substr(0, slash);

        auto& dm = dirs_[dir];
        if (dm.path.empty()) {
            dm.path = dir;
            // Stat once for both importance and initial mtime
            struct stat st;
            if (::stat(dir.c_str(), &st) == 0)
                dm.dir_mtime = st.st_mtime;
            dm.importance_group = classify_importance(dir, dm.dir_mtime);
        }
        dm.file_count++;
    }
    std::cerr << "[watcher] Seeded " << dirs_.size() << " directories\n";
}

void Watcher::start() {
    running_ = true;
    auto t0 = std::chrono::steady_clock::now();
    last_poll_   = t0;
    last_adjust_ = t0;
    last_decay_  = t0;
    thread_ = std::thread(&Watcher::run, this);
}

void Watcher::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
}

// ---- Search hit -------------------------------------------------------------

void Watcher::on_search_hit(const std::string& fullpath) {
    auto slash = fullpath.rfind('/');
    if (slash == std::string::npos) return;
    std::string dir = fullpath.substr(0, slash);

    std::lock_guard lock(mutex_);
    propagate_heat(dir, HEAT_PER_HIT);
}

// 祖先链传播：命中目录 100% → 父目录 50% → 祖父 25%。不传兄弟。
// 几何衰减避免热度扩散到无关目录。
void Watcher::propagate_heat(const std::string& dir, int amount) {
    add_heat(dir, amount);
    auto p = parent_path(dir);
    if (!p.empty()) {
        add_heat(p, amount / 2);
        auto gp = parent_path(p);
        if (!gp.empty())
            add_heat(gp, amount / 4);
    }
}

void Watcher::add_heat(const std::string& dir, int amount) {
    if (amount <= 0) return;
    auto it = dirs_.find(dir);
    if (it == dirs_.end()) return;
    it->second.heat += amount;
    it->second.last_hit = now_ts();
}

// ---- Stats ------------------------------------------------------------------

Watcher::Stats Watcher::get_stats() const {
    std::lock_guard lock(mutex_);
    Stats s;
    s.watch_count    = wd_to_path_.size();
    s.watch_max      = system_watch_max();
    s.events_processed = events_processed_;
    s.last_diff_duration_sec = last_diff_duration_sec_;
    s.index_size     = index_.size();
    s.dirty          = dirty_;
    for (const auto& [path, dm] : dirs_) {
        if (dm.has_watch) s.with_watch++; else s.without_watch++;
    }
    return s;
}

// ---- Main loop --------------------------------------------------------------

void Watcher::run() {
    std::cerr << "[watcher] Started (inotify fd=" << inotify_fd_ << ")\n";

    { std::lock_guard lock(mutex_); adjust_watches(); }

    while (running_) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(inotify_fd_, &fds);

        struct timeval tv{1, 0};
        int ret = select(inotify_fd_ + 1, &fds, nullptr, nullptr, &tv);
        if (ret < 0) {
            if (errno == EINTR) continue;
            std::cerr << "[watcher] select error: " << std::strerror(errno) << "\n";
            break;
        }

        auto now = std::chrono::steady_clock::now();

        if (ret > 0 && FD_ISSET(inotify_fd_, &fds))
            process_events();

        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_adjust_).count() >= ADJUST_SEC) {
            std::lock_guard lock(mutex_);
            adjust_watches();
            last_adjust_ = now;
        }

        auto poll_interval = dirty_.load() ? 1 : POLL_SEC;
        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_poll_).count() >= static_cast<int>(poll_interval)) {
            periodic_poll();
            last_poll_ = now;
            if (dirty_.exchange(false))
                std::cerr << "[watcher] Overflow recovery poll complete\n";
        }

        if (std::chrono::duration_cast<std::chrono::seconds>(
                now - last_decay_).count() >= DECAY_SEC) {
            std::lock_guard lock(mutex_);
            decay_heat();
            last_decay_ = now;
        }
    }

    std::cerr << "[watcher] Stopped\n";
}

// ---- Heat decay -------------------------------------------------------------

void Watcher::decay_heat() {
    for (auto& [path, dm] : dirs_)
        dm.heat = static_cast<int>(dm.heat * DECAY_FACTOR);
}

// ---- inotify ---------------------------------------------------------------

void Watcher::process_events() {
    char buf[4096 * 4];
    ssize_t n = read(inotify_fd_, buf, sizeof(buf));
    if (n <= 0) {
        if (n < 0 && errno != EAGAIN) {
            static int err_count = 0;
            if (err_count++ == 0)
                std::cerr << "[watcher] read error: " << std::strerror(errno)
                          << " (suppressed)\n";
        }
        return;
    }

    std::lock_guard lock(mutex_);
    time_t now = now_ts();

    for (char* p = buf; p < buf + n; ) {
        auto* event = reinterpret_cast<struct inotify_event*>(p);
        p += sizeof(struct inotify_event) + event->len;
        events_processed_++;

        if (event->mask & IN_Q_OVERFLOW) {
            dirty_ = true;
            std::cerr << "[watcher] inotify queue overflow — will poll-recover\n";
            continue;
        }

        auto wit = wd_to_path_.find(event->wd);
        if (wit == wd_to_path_.end()) continue;

        std::string dir = wit->second;
        std::string name(event->name, event->len > 0 ? event->len - 1 : 0);
        std::string fullpath = dir + "/" + name;

        auto dit = dirs_.find(dir);
        if (dit != dirs_.end())
            dit->second.last_change = now;

        if (event->mask & (IN_DELETE_SELF | IN_MOVE_SELF))
            remove_watch(dir);

        if (event->mask & (IN_DELETE | IN_MOVED_FROM))
            index_.remove(fullpath);

        if (event->mask & (IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE)) {
            struct stat st;
            if (::stat(fullpath.c_str(), &st) == 0 && S_ISREG(st.st_mode))
                index_.insert(FileEntry(name, fullpath,
                                        static_cast<std::uintmax_t>(st.st_size),
                                        st.st_mtime));
        }
    }
}

// ---- Periodic mtime poll ----------------------------------------------------

void Watcher::periodic_poll() {
    std::lock_guard lock(mutex_);

    std::vector<std::string> targets;
    for (const auto& [path, dm] : dirs_)
        if (!dm.has_watch) targets.push_back(path);
    if (targets.empty()) return;

    // 分 6 批轮询：每 10 分钟 1/6，1 小时全覆盖。静态偏移轮转批次，避免 I/O 尖峰。
    static size_t batch_offset = 0;
    size_t batch_size = std::max(size_t(1), targets.size() / 6);
    batch_offset = batch_offset % targets.size();

    auto t0 = std::chrono::steady_clock::now();
    size_t checked = 0;

    for (size_t i = batch_offset;
         i < targets.size() && checked < batch_size; i++, checked++)
    {
        auto it = dirs_.find(targets[i]);
        if (it != dirs_.end()) diff_and_update(it->second);
    }

    batch_offset += batch_size;
    last_diff_duration_sec_ =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// ---- diff_and_update (add + remove) -----------------------------------------

void Watcher::diff_and_update(DirMeta& dm) {
    // mtime 未变则跳过 —— 内核缓存，微秒级。变了才列目录做 diff。
    struct stat st;
    if (::stat(dm.path.c_str(), &st) != 0) return;
    if (st.st_mtime <= dm.last_scan && dm.last_scan > 0) return;
    dm.last_scan = now_ts();

    auto current_names = list_dir(dm.path);
    std::unordered_set<std::string> on_disk;
    on_disk.reserve(current_names.size());
    for (const auto& name : current_names) on_disk.insert(name);

    std::string prefix = dm.path + "/";

    // Collect files to remove: index entries under this directory that
    // are no longer on disk.  Lock order: watcher mutex → index mutex.
    auto indexed_paths = index_.paths_under_prefix(prefix);
    for (const auto& fp : indexed_paths) {
        // Only handle direct children (skip deeper subdir entries)
        std::string relative = fp.substr(prefix.size());
        if (relative.find('/') != std::string::npos) continue;
        if (!on_disk.count(relative))
            index_.remove(fp);
    }

    // Add files on disk that are new (not already in index)
    for (const auto& name : current_names) {
        std::string fullpath = dm.path + "/" + name;
        if (index_.contains(fullpath)) continue;  // already indexed, skip stat
        struct stat fst;
        if (::stat(fullpath.c_str(), &fst) != 0) continue;
        if (!S_ISREG(fst.st_mode)) continue;
        index_.insert(FileEntry(name, fullpath,
                                static_cast<std::uintmax_t>(fst.st_size),
                                fst.st_mtime));
    }
}

// ---- Watch assignment -------------------------------------------------------

void Watcher::adjust_watches() {
    struct Candidate { std::string path; int imp; int hg; size_t fc; };
    std::vector<Candidate> ranked;
    ranked.reserve(dirs_.size());
    for (const auto& [path, dm] : dirs_)
        ranked.push_back({path, dm.importance_group, dm.heat_group(), dm.file_count});

    // 三级分层排序：重要性分组 ↑ → 热度分组 ↓ → 文件数 ↓
    std::sort(ranked.begin(), ranked.end(),
              [](const Candidate& a, const Candidate& b) {
                  if (a.imp != b.imp) return a.imp < b.imp;   // 数字小的优先
                  if (a.hg  != b.hg)  return a.hg  > b.hg;    // 热度高的优先
                  return a.fc > b.fc;                           // 文件多的优先
              });

    size_t limit = watch_limit();
    size_t slot = 0;
    for (auto& c : ranked) {
        auto it = dirs_.find(c.path);
        if (it == dirs_.end()) continue;
        if (pin_dirs_.count(c.path)) {
            if (!it->second.has_watch) add_watch(it->second.path);
            continue;
        }
        {
            auto slash = c.path.rfind('/');
            std::string base = (slash != std::string::npos) ? c.path.substr(slash + 1) : c.path;
            if (watch_exclude_.count(base)) {
                if (it->second.has_watch) remove_watch(it->second.path);
                continue;
            }
        }
        if (slot < limit) {
            if (!it->second.has_watch) add_watch(it->second.path);
            slot++;
        } else {
            if (it->second.has_watch) remove_watch(it->second.path);
        }
    }
}

void Watcher::add_watch(const std::string& dir_path) {
    if (wd_to_path_.size() >= watch_limit()) return;
    uint32_t mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO
                  | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
    int wd = inotify_add_watch(inotify_fd_, dir_path.c_str(), mask);
    if (wd >= 0) {
        wd_to_path_[wd] = dir_path;
        auto it = dirs_.find(dir_path);
        if (it != dirs_.end()) { it->second.has_watch = true; it->second.watch_fd = wd; }
    }
}

void Watcher::remove_watch(const std::string& dir_path) {
    auto it = dirs_.find(dir_path);
    if (it != dirs_.end() && it->second.watch_fd >= 0) {
        inotify_rm_watch(inotify_fd_, it->second.watch_fd);
        wd_to_path_.erase(it->second.watch_fd);
        it->second.has_watch = false;
        it->second.watch_fd = -1;
    }
}

// ---- Telemetry --------------------------------------------------------------

void Watcher::log_event(const std::string& dir, const std::string& action,
                        const std::string& reason) {
    if (stats_path_.empty()) return;
    auto it = dirs_.find(dir);
    int heat  = (it != dirs_.end()) ? it->second.heat      : 0;
    size_t fc = (it != dirs_.end()) ? it->second.file_count : 0;
    bool   hw = (it != dirs_.end()) ? it->second.has_watch  : false;

    std::ofstream ofs(stats_path_, std::ios::app);
    if (!ofs) return;
    ofs << "{\"ts\":" << now_ts()
        << ",\"dir\":\"" << json_escape(dir)
        << "\",\"heat\":" << heat
        << ",\"file_count\":" << fc
        << ",\"has_watch\":" << (hw ? "true" : "false")
        << ",\"action\":\"" << action
        << "\",\"reason\":\"" << reason
        << "\"}\n";
}

} // namespace ff
