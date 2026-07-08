#pragma once

#include "file_entry.hpp"

#include <string>
#include <unordered_set>
#include <vector>

namespace ff {

/// 文件系统扫描器 —— 递归遍历目录并收集 FileEntry。
///
/// 扫描目标由白名单（REAL_FS）筛选，扫描边界由 /proc/mounts 全部挂载点隔离，
/// 两者独立，防止穿入虚拟/网络文件系统。
class Scanner {
public:
    /// 设置扫描时跳过的目录名（basename 匹配，如 "node_modules"）。
    void set_exclude_dirs(std::vector<std::string> patterns) {
        exclude_dirs_ = std::move(patterns);
    }

    /// 递归扫描单个根目录。
    /// @param sub_mounts  要跳过的子挂载点集合（由 scan_all 统一管理以避免重复计数）
    /// @return 收集到的文件条目（未排序）
    std::vector<FileEntry> scan(const std::string& root_path,
                                const std::unordered_set<std::string>& sub_mounts
                                    = {});

    /// 扫描 /proc/mounts 中所有白名单文件系统挂载点。
    std::vector<FileEntry> scan_all();

private:
    /// 扫描时跳过的目录名列表（basename 匹配）
    std::vector<std::string> exclude_dirs_;
};

} // namespace ff
