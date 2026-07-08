#pragma once

#include "file_entry.hpp"

#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace ff {

/// 线程安全的内存文件索引。
///
/// 核心是一个按 filename（大小写不敏感）排序的 vector，辅以
/// fullpath → 下标 的 unordered_map 实现 O(1) 删除。
///
/// 读操作（search_*）持共享锁，写操作（insert/remove/build）持独占锁。
class Index {
public:
    /// 用已排序的条目列表重建索引。
    void build(std::vector<FileEntry> entries);

    // 查询（共享锁，多线程并发安全）
    std::vector<FileEntry> search_prefix(const std::string& prefix) const;
    std::vector<FileEntry> search_substr(const std::string& substr) const;
    /// 多关键词 AND 搜索，单次遍历检查所有关键词。
    std::vector<FileEntry> search(const std::string& query) const;

    // 增量更新（独占锁）
    /// 插入条目。如果 fullpath 已存在则原地更新（upsert）。
    void insert(FileEntry entry);
    /// 按 fullpath 删除。O(1) 查找 + O(n) 移位。
    void remove(const std::string& fullpath);

    /// 返回以 prefix 为前缀的所有 fullpath。O(n) 线性扫描，
    /// 仅由 Watcher diff 调用（低频，每次仅处理变更目录）。
    std::vector<std::string> paths_under_prefix(const std::string& prefix) const;

    /// O(1) 检查 fullpath 是否在索引中。
    bool contains(const std::string& fullpath) const {
        std::shared_lock lock(mutex_);
        return path_to_idx_.count(fullpath) > 0;
    }

    size_t size() const {
        std::shared_lock lock(mutex_);
        return entries_.size();
    }

private:
    mutable std::shared_mutex mutex_;
    std::vector<FileEntry> entries_;                     // 按 filename 排序
    std::unordered_map<std::string, size_t> path_to_idx_; // fullpath → 下标
};

} // namespace ff
