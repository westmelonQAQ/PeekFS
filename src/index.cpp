#include "index.hpp"

#include <algorithm>
#include <sstream>

namespace ff {

void Index::build(std::vector<FileEntry> entries) {
    std::sort(entries.begin(), entries.end(),
              [](const FileEntry& a, const FileEntry& b) {
                  return ci_compare(a.filename, b.filename) < 0;
              });
    std::lock_guard<std::shared_mutex> lock(mutex_);
    entries_ = std::move(entries);
    path_to_idx_.clear();
    path_to_idx_.reserve(entries_.size());
    for (size_t i = 0; i < entries_.size(); ++i)
        path_to_idx_[entries_[i].fullpath] = i;
}

std::vector<FileEntry> Index::search_prefix(const std::string& prefix) const {
    if (prefix.empty()) return {};
    std::shared_lock lock(mutex_);
    std::vector<FileEntry> results;
    auto it = std::lower_bound(
        entries_.begin(), entries_.end(), prefix,
        [](const FileEntry& e, const std::string& p) {
            return ci_compare(e.filename, p) < 0;
        });
    for (; it != entries_.end(); ++it) {
        if (!ci_starts_with(it->filename, prefix)) break;
        results.push_back(*it);
    }
    return results;
}

std::vector<FileEntry> Index::search_substr(const std::string& substr) const {
    if (substr.empty()) return {};
    std::shared_lock lock(mutex_);
    std::vector<FileEntry> results;
    for (const auto& entry : entries_) {
        if (ci_contains(entry.filename, substr))
            results.push_back(entry);
    }
    return results;
}

std::vector<FileEntry> Index::search(const std::string& query) const {
    if (query.empty()) return {};
    std::vector<std::string> keywords;
    {
        std::istringstream iss(query);
        std::string word;
        while (iss >> word) keywords.push_back(word);
    }
    if (keywords.empty()) return {};
    std::shared_lock lock(mutex_);

    // Single pass: check all keywords against each entry
    std::vector<FileEntry> results;
    for (const auto& entry : entries_) {
        bool all_match = true;
        for (const auto& kw : keywords) {
            if (!ci_contains(entry.filename, kw)) {
                all_match = false;
                break;
            }
        }
        if (all_match) results.push_back(entry);
    }
    return results;
}

std::vector<std::string> Index::paths_under_prefix(const std::string& prefix) const {
    std::shared_lock lock(mutex_);
    std::vector<std::string> paths;
    for (const auto& e : entries_) {
        if (e.fullpath.size() > prefix.size()
            && e.fullpath.compare(0, prefix.size(), prefix) == 0)
            paths.push_back(e.fullpath);
    }
    return paths;
}

void Index::insert(FileEntry entry) {
    std::lock_guard<std::shared_mutex> lock(mutex_);
    auto mit = path_to_idx_.find(entry.fullpath);
    if (mit != path_to_idx_.end()) { entries_[mit->second] = std::move(entry); return; }
    auto it = std::lower_bound(entries_.begin(), entries_.end(), entry.filename,
        [](const FileEntry& e, const std::string& f) { return ci_compare(e.filename, f) < 0; });
    size_t idx = static_cast<size_t>(it - entries_.begin());
    entries_.insert(it, std::move(entry));
    for (size_t i = idx; i < entries_.size(); ++i)
        path_to_idx_[entries_[i].fullpath] = i;
}

void Index::remove(const std::string& fullpath) {
    std::lock_guard<std::shared_mutex> lock(mutex_);
    auto mit = path_to_idx_.find(fullpath);
    if (mit == path_to_idx_.end()) return;
    size_t idx = mit->second;
    path_to_idx_.erase(mit);
    entries_.erase(entries_.begin() + static_cast<ptrdiff_t>(idx));
    for (size_t i = idx; i < entries_.size(); ++i)
        path_to_idx_[entries_[i].fullpath] = i;
}

} // namespace ff
