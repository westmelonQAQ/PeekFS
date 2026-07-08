#include "scanner.hpp"

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <unordered_set>

namespace fs = std::filesystem;

namespace ff {

// ---- 文件系统类型分类 -------------------------------------------------------

// 默认只扫描这些真实本地文件系统。
// 扫描边界由 read_mounts() 单独处理 —— /proc/mounts 全部条目都作为边界，
// 所以网络 FS（nfs/cifs）、互操作层（9p/drvfs）、虚拟 FS 永远不会被误入。
static const std::unordered_set<std::string> REAL_FS = {
    // Linux 原生
    "btrfs", "ext2", "ext3", "ext4", "f2fs",
    "jfs", "nilfs2", "reiserfs", "xfs", "zfs",
    // 可移动设备
    "exfat", "iso9660", "ntfs", "ntfs3", "udf", "vfat",
    // Apple（双系统 / 外接硬盘）
    "hfs", "hfsplus",
    // FUSE（绝大多数场景是 ntfs-3g/exfat-fuse 本地挂载；
    // 远程 sshfs/rclone 等少数情况交给阶段四配置文件排除）
    "fuse", "fuseblk",
};

/**
 * @brief 判断文件系统类型是否为真实文件系统
 * @param fs_type 文件系统类型字符串
 * @return 如果是真实文件系统返回 true，否则返回 false
 */
static bool is_real_fs(const std::string& fs_type) {
    return REAL_FS.find(fs_type) != REAL_FS.end();
}

// ---- 挂载点发现 -------------------------------------------------------------

/**
 * @brief 读取 /proc/mounts，返回所有挂载点（作为扫描边界）和真实文件系统挂载点（作为扫描起点）
 * @param scan_roots 输出：真实文件系统挂载点列表（用于启动扫描）
 * @return 所有挂载点路径的集合（用于边界隔离，避免跨文件系统进入虚拟/网络挂载点）
 */
static std::unordered_set<std::string> read_mounts(std::vector<std::string>& scan_roots) {
    std::unordered_set<std::string> all_mounts;

    std::ifstream mounts_file("/proc/mounts");
    if (!mounts_file.is_open()) {
        std::cerr << "[warn] 无法读取 /proc/mounts，回退到根目录 /\n";
        scan_roots = {"/"};
        all_mounts.insert("/");
        return all_mounts;
    }

    std::vector<std::string> real_mounts;
    std::string line;
    while (std::getline(mounts_file, line)) {
        std::istringstream iss(line);
        std::string device, mountpoint, fstype;
        if (!(iss >> device >> mountpoint >> fstype)) continue;

        // 所有挂载点都加入边界集合（防止扫描进入虚拟/网络文件系统）
        all_mounts.insert(mountpoint);

        // 只有真实文件系统才作为扫描起点
        if (is_real_fs(fstype)) {
            real_mounts.push_back(mountpoint);
        }
    }

    if (real_mounts.empty()) {
        std::cerr << "[warn] 未找到真实挂载点，回退到根目录 /\n";
        scan_roots = {"/"};
        return all_mounts;
    }

    // 按路径长度排序（短路径在前）—— 父目录优先于子目录
    std::sort(real_mounts.begin(), real_mounts.end(),
              [](const std::string& a, const std::string& b) {
                  return a.size() < b.size()
                      || (a.size() == b.size() && a < b);
              });

    // 移除被父挂载点覆盖的子挂载点（例如 /home 在 / 下，不必单独扫描）
    for (const auto& mp : real_mounts) {
        bool is_child = false;
        for (const auto& existing : scan_roots) {
            if (mp.size() > existing.size()
                && mp.compare(0, existing.size(), existing) == 0
                && mp[existing.size()] == '/') {
                is_child = true;
                break;
            }
        }
        if (!is_child) scan_roots.push_back(mp);
    }

    return all_mounts;
}

// ---- 扫描功能（手动递归实现，实现每个目录的错误隔离）------------------------

// 已知的虚拟路径 —— 无论挂载点如何过滤，这些路径总是被跳过。
static const std::unordered_set<std::string> SKIP_PATHS = {
    "/proc", "/sys", "/dev", "/run",  // Linux 虚拟文件系统
};

/**
 * @brief 判断是否应该跳过指定路径
 * @param p 路径字符串
 * @return 如果应该跳过返回 true，否则返回 false
 */
static bool should_skip_path(const std::string& p) {
    // 检查是否是已知的虚拟路径
    if (SKIP_PATHS.count(p)) return true;
    // 检查是否在已知虚拟根路径下
    for (const auto& vp : SKIP_PATHS) {
        if (p.size() > vp.size()
            && p.compare(0, vp.size(), vp) == 0
            && p[vp.size()] == '/')
            return true;
    }
    return false;
}

/**
 * @brief 递归扫描目录，收集普通文件
 * @param dir 当前扫描的目录路径
 * @param entries 存储文件条目的容器（输出参数）
 * @param sub_mounts 需要跳过的子挂载点集合
 * @param progress 扫描进度计数器（原子变量，线程安全）
 * 
 * 使用手动递归实现，这样某个子目录的权限/IO错误不会影响其兄弟目录的扫描。
 */
static void scan_dir(const fs::path& dir, std::vector<FileEntry>& entries,
                     const std::unordered_set<std::string>& sub_mounts,
                     const std::vector<std::string>& exclude_dirs,
                     std::atomic<size_t>& progress)
{
    std::error_code ec;
    fs::directory_iterator it;
    try {
        it = fs::directory_iterator(dir, ec);
    } catch (const fs::filesystem_error&) {
        return;  // 无法打开目录，直接返回
    }
    if (ec) return;  // 有错误发生

    const fs::directory_iterator end;

    while (it != end) {
        fs::path p;
        bool is_dir = false;
        bool is_sym = false;

        try {
            p = it->path();

            // 每扫描 50000 个条目报告一次进度
            auto n = progress.fetch_add(1, std::memory_order_relaxed);
            if (n > 0 && n % 50000 == 0) {
                std::cerr << "[info]   ... " << n << " 个条目已扫描\r" << std::flush;
            }

            // 跳过虚拟路径
            if (should_skip_path(p.string())) { ++it; continue; }
            // 跳过子挂载点（避免重复扫描）
            if (sub_mounts.count(p.string())) { ++it; continue; }
            // 跳过配置中排除的目录
            if (std::find(exclude_dirs.begin(), exclude_dirs.end(),
                          p.filename().string()) != exclude_dirs.end()) {
                ++it; continue;
            }

            // 符号链接：收入索引但不递归 —— 用户能搜到 symlink 本身，
            // 也不触发循环（如 npm 包互链）
            is_sym = it->is_symlink(ec);
            if (ec) { ec.clear(); }

            if (!is_sym) {
                // 判断是否为目录（symlink 已排除，不会跟踪循环）
                is_dir = it->is_directory(ec);
                if (ec) { ec.clear(); ++it; continue; }
            }

            ++it;  // 在递归/处理前先推进迭代器
        } catch (const fs::filesystem_error&) {
            try { ++it; } catch (const fs::filesystem_error&) { return; }
            continue;
        }

        if (is_sym) {
            // 符号链接当文件收入（不递归，lstat 取自身属性）
            struct stat st; time_t mt = 0; uintmax_t sz = 0;
            if (::lstat(p.c_str(), &st) == 0) { sz = st.st_size; mt = st.st_mtime; }
            entries.emplace_back(p.filename().string(), p.string(), sz, mt);
        } else if (is_dir) {
            // 目录自身收入索引（is_dir=true），同时递归扫描子目录
            struct stat st{}; time_t mt = 0;
            if (::lstat(p.c_str(), &st) == 0) mt = st.st_mtime;
            entries.emplace_back(p.filename().string(), p.string(),
                                 static_cast<std::uintmax_t>(st.st_size), mt, true);
            scan_dir(p, entries, sub_mounts, exclude_dirs, progress);
        } else {
            // 普通文件
            struct stat st; time_t mt = 0; uintmax_t sz = 0;
            if (::lstat(p.c_str(), &st) == 0) { sz = st.st_size; mt = st.st_mtime; }
            entries.emplace_back(p.filename().string(), p.string(), sz, mt);
        }
    }
}

/**
 * @brief 扫描指定根目录下的所有文件
 * @param root_path 根目录路径
 * @param sub_mounts 需要跳过的子挂载点集合
 * @return 文件条目列表
 */
std::vector<FileEntry> Scanner::scan(const std::string& root_path,
                                     const std::unordered_set<std::string>& sub_mounts)
{
    std::vector<FileEntry> entries;
    entries.reserve(200'000);  // 预分配容量，避免频繁扩容

    fs::path root(root_path);

    std::error_code ec;
    // 检查路径是否存在且为目录
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        std::cerr << "[warn] 跳过 " << root_path << ": "
                  << (ec ? ec.message() : "不是目录") << "\n";
        return entries;
    }

    std::atomic<size_t> progress{0};
    scan_dir(root, entries, sub_mounts, exclude_dirs_, progress);
    return entries;
}

/**
 * @brief 扫描系统中所有真实文件系统挂载点
 * @return 所有扫描到的文件条目列表
 */
std::vector<FileEntry> Scanner::scan_all() {
    // 读取挂载表：scan_roots = 真实文件系统（扫描起点），all_mounts = 全部挂载点（边界隔离）
    std::vector<std::string> scan_roots;
    auto all_mounts = read_mounts(scan_roots);

    std::cerr << "[info] 扫描起点: " << scan_roots.size() << " 个, "
              << "边界隔离点: " << all_mounts.size() << " 个\n";
    for (const auto& mp : scan_roots) {
        std::cerr << "[info]   扫描: " << mp << "\n";
    }

    // 把所有挂载点（包括虚拟/网络文件系统）作为边界 —— 扫描时遇到就跳过，
    // 防止进入 /proc, /sys, /mnt/c (9p) 等非目标文件系统
    std::unordered_set<std::string> sub_mounts = all_mounts;

    std::vector<FileEntry> all_entries;
    all_entries.reserve(1'000'000);

    for (const auto& mp : scan_roots) {
        std::cerr << "[info] 正在扫描 " << mp << " ..." << std::endl;

        // 把当前挂载点从边界集合中移除，允许进入
        sub_mounts.erase(mp);
        auto entries = scan(mp, sub_mounts);
        sub_mounts.insert(mp);  // 恢复

        std::cerr << "[info]   -> " << entries.size() << " 个文件\n";
        all_entries.insert(all_entries.end(),
                           std::make_move_iterator(entries.begin()),
                           std::make_move_iterator(entries.end()));
    }

    return all_entries;
}

} // namespace ff