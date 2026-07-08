#include "config.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>

namespace ff {

// ---- Minimal TOML parser (sections, strings, ints, arrays) ------------------

// Trim leading/trailing whitespace
static std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

// Parse a TOML array of strings like ["a", "b", "c"]
static std::vector<std::string> parse_string_array(const std::string& raw) {
    std::vector<std::string> out;
    auto s = trim(raw);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']') return out;

    s = trim(s.substr(1, s.size() - 2));  // strip [ ]
    if (s.empty()) return out;

    size_t pos = 0;
    while (pos < s.size()) {
        // Skip whitespace and commas
        while (pos < s.size() && (std::isspace(s[pos]) || s[pos] == ',')) pos++;
        if (pos >= s.size()) break;

        if (s[pos] == '"') {
            size_t end = s.find('"', pos + 1);
            if (end == std::string::npos) break;
            out.push_back(s.substr(pos + 1, end - pos - 1));
            pos = end + 1;
        } else {
            // Unquoted value
            size_t end = pos;
            while (end < s.size() && s[end] != ',' && !std::isspace(s[end])) end++;
            out.push_back(s.substr(pos, end - pos));
            pos = end;
        }
    }
    return out;
}

// Parse a simple TOML value (string, int, bool, array of strings)
static void parse_value(const std::string& raw, Config& cfg,
                        const std::string& section, const std::string& key) {
    auto v = trim(raw);

    // String array
    if (!v.empty() && v.front() == '[') {
        auto arr = parse_string_array(v);
        if (section == "scan" && key == "exclude") {
            cfg.scan.exclude = std::move(arr);
        }
        if (section == "watch" && key == "pin") {
            cfg.watch.pin = std::move(arr);
        }
        if (section == "watch" && key == "exclude") {
            cfg.watch.exclude = std::move(arr);
        }
        if (section == "watch" && key == "max_watches") {
            cfg.watch.max_watches = static_cast<size_t>(std::stoull(v));
        }
        // UI string values
        if (section == "ui" && key == "highlight_color") {
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
                cfg.ui.highlight_color = v.substr(1, v.size() - 2);
        }
        if (section == "ui" && key == "theme") {
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"')
                cfg.ui.theme = v.substr(1, v.size() - 2);
        }
        return;
    }

    // Quoted string
    if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
        // (no string config values yet)
        return;
    }

    // Integer
    bool is_int = !v.empty() && (std::isdigit(v[0]) || v[0] == '-');
    if (is_int) {
        int val = std::stoi(v);
        if (section == "watch" && key == "min_file_count") {
            cfg.watch.min_file_count = val;
        }
        return;
    }

    // Bool
    if (v == "true" || v == "false") {
        // (no bool config values yet)
        return;
    }
}

Config Config::load(const std::string& path) {
    Config cfg;

    std::ifstream in(path);
    if (!in.is_open()) return cfg;  // no config → use defaults

    std::string line, section;
    while (std::getline(in, line)) {
        // Strip inline comment
        auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);

        line = trim(line);
        if (line.empty()) continue;

        // Section header: [section]
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }

        // Key = value
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));

        parse_value(val, cfg, section, key);
    }

    return cfg;
}

void Config::write_defaults(const std::string& path) {
    // Create parent directory
    auto slash = path.rfind('/');
    if (slash != std::string::npos) {
        std::string dir = path.substr(0, slash);
        mkdir(dir.c_str(), 0755);  // best-effort, may already exist
    }

    // Don't overwrite existing config
    struct stat st;
    if (::stat(path.c_str(), &st) == 0) return;

    std::ofstream out(path);
    if (!out) return;

    out << "# PeekFS configuration\n"
        << "# https://github.com/peekfs/flashfind\n"
        << "\n"
        << "[scan]\n"
        << "# Directories to permanently skip during scanning.\n"
        << "exclude = [\"node_modules\", \".git\", \"__pycache__\", \".cargo\", \"target\"]\n"
        << "\n"
        << "[watch]\n"
        << "# Minimum file count for a directory to be eligible for inotify watch.\n"
        << "min_file_count = 100\n"
        << "# Directories to always keep watched (highest priority).\n"
        << "pin = []\n"
        << "# Directories to never watch.\n"
        << "exclude = []\n"
        << "# Maximum inotify watches (0 = auto-detect from /proc).\n"
        << "# Edit this to override: fs --stats to see current usage.\n"
        << "max_watches = 0\n"
        << "\n"
        << "[ui]\n"
        << "# Color theme: \"dark\" or \"light\".\n"
        << "theme = \"dark\"\n"
        << "# Keyword highlight color (empty = auto). Examples: \"1;36\" (cyan), \"1;33\" (yellow).\n"
        << "# https://en.wikipedia.org/wiki/ANSI_escape_code#3/4_bit\n"
        << "highlight_color = \"\"\n";

    std::cerr << "[config] Wrote default config to " << path << "\n";
}

} // namespace ff
