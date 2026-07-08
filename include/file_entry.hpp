#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <string>

namespace ff {

/**
 * @brief 文件条目结构体，存储文件的基本信息
 */
struct FileEntry {
    std::string filename;   ///< 文件名（basename），用作排序键
    std::string fullpath;   ///< 文件绝对路径
    std::uintmax_t size;    ///< 文件大小（字节）
    time_t mtime;           ///< 修改时间戳

    /// 默认构造函数
    FileEntry() = default;

    /**
     * @brief 带参数的构造函数
     * @param fname 文件名
     * @param fpath 文件完整路径
     * @param sz 文件大小
     * @param mt 修改时间
     */
    FileEntry(std::string fname, std::string fpath, std::uintmax_t sz, time_t mt)
        : filename(std::move(fname))
        , fullpath(std::move(fpath))
        , size(sz)
        , mtime(mt) {}
};

/**
 * @brief 大小写不敏感的字符串比较（用于排序和搜索）
 * @param a 第一个字符串
 * @param b 第二个字符串
 * @return 负数表示 a < b，正数表示 a > b，零表示相等
 */
inline int ci_compare(const std::string& a, const std::string& b) {
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        int diff = std::tolower(static_cast<unsigned char>(a[i]))
                 - std::tolower(static_cast<unsigned char>(b[i]));
        if (diff != 0) return diff;
    }
    if (a.size() < b.size()) return -1;
    if (a.size() > b.size()) return 1;
    return 0;
}

/**
 * @brief 大小写不敏感的前缀检查
 * @param str 源字符串
 * @param prefix 前缀字符串
 * @return 如果 str 以 prefix 开头返回 true，否则返回 false
 */
inline bool ci_starts_with(const std::string& str, const std::string& prefix) {
    if (str.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(str[i]))
            != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    }
    return true;
}

/**
 * @brief 大小写不敏感的子串包含检查
 * @param str 源字符串
 * @param substr 要查找的子串
 * @return 如果 str 包含 substr 返回 true，否则返回 false
 */
inline bool ci_contains(const std::string& str, const std::string& substr) {
    if (substr.empty()) return true;
    if (str.size() < substr.size()) return false;
    auto it = std::search(
        str.begin(), str.end(),
        substr.begin(), substr.end(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    return it != str.end();
}

} // namespace ff