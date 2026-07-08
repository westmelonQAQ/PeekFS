#pragma once

#include <string>
#include <vector>

namespace ff {

/// 应用配置，从 ~/.config/peekfs/config.toml 加载。
struct Config {
    /// 扫描相关配置
    struct Scan {
        /// 扫描时永久跳过的目录名（basename 匹配，如 "node_modules"）
        std::vector<std::string> exclude;
    } scan;

    /// 实时监控相关配置
    struct Watch {
        /// 目录下最少文件数才考虑分配 inotify watch
        int min_file_count = 100;
        /// 始终分配 watch 的目录（basename 匹配，最高优先级）
        std::vector<std::string> pin;
        /// 永不分配 watch 的目录名（basename 匹配）
        std::vector<std::string> exclude;
        /// inotify watch 数量上限（%d 为自动读取系统值 /proc/sys/fs/inotify/max_user_watches）
        size_t max_watches = 0;
    } watch;

    /// 界面相关配置
    struct UI {
        /// 终端主题："dark" | "light"
        std::string theme = "dark";
        /// 关键词高亮色（ANSI 颜色码），空串 = 自动（dark → 亮青，light → 亮蓝）
        std::string highlight_color;
    } ui;

    /// 从 TOML 文件加载配置。文件不存在时返回默认值。
    static Config load(const std::string& path);

    /// 生成默认配置文件（仅当文件不存在时）。
    static void write_defaults(const std::string& path);
};

} // namespace ff
