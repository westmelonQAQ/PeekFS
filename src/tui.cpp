/// ANSI TUI for PeekFS — zero dependencies.
///
/// Layout:
///   ┌─ status bar: "PeekFS"  N results  [time↑] size name"
///   │
///   │  result list (scrollable, highlighted matches)
///   │
///   └─ input line: "> query"
///
/// Keys:
///   type  → search      ←→ → switch sort dimension
///   ↑↓   → navigate     Tab → toggle sort direction
///   Enter → open file    Esc → quit

#include "config.hpp"
#include "tui.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

// ---- Terminal low-level -----------------------------------------------------

static struct termios g_orig;
static bool g_saved = false;

// 设置终端原始模式：关闭回显、关闭行缓冲、关闭信号生成（Ctrl-C 自行处理），
// VMIN=0 VTIME=1 实现 100ms 轮询非阻塞读取。
static void term_raw() {
    if (tcgetattr(STDIN_FILENO, &g_orig) < 0) return;
    g_saved = true;
    struct termios raw = g_orig;
    raw.c_lflag &= ~(ECHO | ICANON | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
}

static void term_restore() {
    if (g_saved) tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
}

static volatile bool g_resized = false;
static void sigwinch_handler(int) { g_resized = true; }

static int term_rows() {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
    return 24;
}
static int term_cols() {
    struct winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    return 80;
}

// ---- ANSI helpers -----------------------------------------------------------

static void ansi(const char* s) { std::cout << "\033[" << s << std::flush; }
static void cls()          { ansi("2J"); ansi("H"); }
static void cursor(int r, int c) { std::cout << "\033[" << r << ';' << c << 'H' << std::flush; }
static void clear_line()   { ansi("2K"); }
static void hide()         { ansi("?25l"); }
static void show()         { ansi("?25h"); }
static void reverse()      { ansi("7m"); }
static void bold()         { ansi("1m"); }
static void fg_yellow()    { ansi("1;33m"); }  // 亮黄加粗
static void fg_blue()      { ansi("1;34m"); }  // 亮蓝加粗（浅色终端备用）
static void reset()        { ansi("0m"); }

// ---- Color detection --------------------------------------------------------

static bool has_color() {
    const char* term = std::getenv("TERM");
    const char* ct   = std::getenv("COLORTERM");
    if (ct && ct[0]) return true;
    if (term) {
        std::string t(term);
        if (t.find("256") != std::string::npos) return true;
        if (t.find("color") != std::string::npos) return true;
    }
    return false;
}
static bool g_color = has_color();
static bool g_dark  = []() {
    const char* bg = std::getenv("COLORFGBG");
    return !bg || std::string(bg).find("light") == std::string::npos;
}();
static std::string g_hl_color;  // 从 config 加载，空串 = 自动

/// 发送高亮 ANSI 码（彩色终端）或 reverse（黑白终端）
static void hl_on(bool selected) {
    if (selected) { bold(); return; }  // 选中行 bold 叠加
    if (g_color) {
        if (!g_hl_color.empty())
            ansi(g_hl_color.c_str());
        else
            g_dark ? ansi("1;36m") : ansi("1;34m");  // 暗→亮青，亮→亮蓝
    } else {
        reverse();
    }
}

// ---- Daemon client ----------------------------------------------------------

static int daemon_fd() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string path = std::string(xdg ? xdg : "/tmp") + "/peekfs.sock";
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd); return -1;
    }
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

struct TuiEntry { std::string fullpath, filename; uintmax_t size = 0; time_t mtime = 0; };

// ---- Sort -------------------------------------------------------------------

enum class SortCol { TIME = 0, SIZE = 1, NAME = 2, COUNT = 3 };  // COUNT=菜单项数
static const char* sort_labels[] = {"time", "size", "name"};

/// 菜单选择索引：0=time, 1=size, 2=name, 3=[Update]
static constexpr int MENU_UPDATE = 3;
static constexpr int MENU_ITEMS = 4;

// ---- Daemon client ----------------------------------------------------------

static FILE* g_stream = nullptr;  // persistent daemon connection

static bool daemon_search(const std::string& query, std::vector<TuiEntry>& results,
                          SortCol col, bool asc) {
    results.clear();
    if (!g_stream) {
        int fd = daemon_fd();
        if (fd < 0) return false;
        g_stream = fdopen(fd, "r+");
        if (!g_stream) { close(fd); return false; }
    }

    std::string cmd = "SEARCH " + query + " SORT " + sort_labels[static_cast<int>(col)]
                    + " " + (asc ? "asc" : "desc") + "\n";
    fputs(cmd.c_str(), g_stream); fflush(g_stream);

    char* lb = nullptr; size_t lc = 0;
    if (getline(&lb, &lc, g_stream) <= 0) {
        // daemon 可能重启了（broken pipe）→ 重连重试一次
        fclose(g_stream); g_stream = nullptr;
        int fd = daemon_fd();
        if (fd < 0) { free(lb); return false; }
        g_stream = fdopen(fd, "r+");
        if (!g_stream) { close(fd); free(lb); return false; }
        fputs(cmd.c_str(), g_stream); fflush(g_stream);
        free(lb); lb = nullptr;
        if (getline(&lb, &lc, g_stream) <= 0) { free(lb); return false; }
    }
    std::string hdr(lb);
    if (hdr.rfind("FLASHFIND/", 0) == 0) {
        if (getline(&lb, &lc, g_stream) <= 0) { free(lb); return false; }
    }
    do {
        std::string line(lb);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (line.empty()) continue;
        if (line.rfind("END ", 0) == 0) break;
        auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        std::string fp = line.substr(0, t1);
        auto t2 = line.find('\t', t1 + 1);
        uintmax_t sz = (t2 != std::string::npos)
            ? std::stoull(line.substr(t1 + 1, t2 - t1 - 1))
            : std::stoull(line.substr(t1 + 1));
        time_t mt = (t2 != std::string::npos)
            ? static_cast<time_t>(std::stoll(line.substr(t2 + 1))) : 0;
        auto sl = fp.rfind('/');
        results.push_back({fp, (sl != std::string::npos) ? fp.substr(sl + 1) : fp, sz, mt});
    } while (getline(&lb, &lc, g_stream) > 0);
    free(lb);
    return true;
}

// ---- Highlighting -----------------------------------------------------------

/// 打印文件名，input 中的关键词用反色高亮。如果行被选中（reverse video），
/// 则关键词改用加粗，避免 reverse 和 reset 互相覆盖。
static void highlight_print(const std::string& text, const std::string& input,
                            bool selected) {
    if (input.empty()) { std::cout << text; return; }

    // Split input into keywords
    std::vector<std::string> keywords;
    std::istringstream iss(input);
    std::string w;
    while (iss >> w) keywords.push_back(w);

    // Find all match intervals [start, end)
    std::vector<std::pair<size_t, size_t>> matches;
    for (const auto& kw : keywords) {
        if (kw.empty()) continue;
        size_t pos = 0;
        while (pos < text.size()) {
            auto it = std::search(text.begin() + pos, text.end(),
                                  kw.begin(), kw.end(),
                                  [](unsigned char a, unsigned char b) {
                                      return std::tolower(a) == std::tolower(b);
                                  });
            if (it == text.end()) break;
            size_t start = static_cast<size_t>(it - text.begin());
            size_t end = start + kw.size();
            matches.emplace_back(start, end);
            pos = end;
        }
    }

    // Sort and merge overlapping intervals
    if (matches.empty()) { std::cout << text; return; }
    std::sort(matches.begin(), matches.end());
    std::vector<std::pair<size_t, size_t>> merged;
    merged.push_back(matches[0]);
    for (size_t i = 1; i < matches.size(); i++) {
        if (matches[i].first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, matches[i].second);
        else
            merged.push_back(matches[i]);
    }

    // 打印：hl_on 根据终端能力和配置自动选择颜色/reverse/bold
    size_t cur = 0;
    for (auto& [s, e] : merged) {
        if (s > cur) std::cout << text.substr(cur, s - cur);
        hl_on(selected);
        std::cout << text.substr(s, e - s);
        if (selected) { reset(); reverse(); }  // back to selection bg
        else reset();
        cur = e;
    }
    if (cur < text.size()) std::cout << text.substr(cur);
}

// ---- Rendering --------------------------------------------------------------

static void render(const std::vector<TuiEntry>& results, int scroll, int selected,
                   const std::string& input, const std::string& status,
                   int menu_idx, SortCol sort_col, bool sort_asc, int rows) {
    // 状态栏：左侧 PeekFS + 结果数，右侧排序菜单 + [Update]
    int cols = term_cols();
    cursor(1, 1); clear_line(); reverse();
    std::cout << " PeekFS  " << status << "  ";
    reset();

    // 右侧菜单，固定右边缘对齐
    std::string right;
    for (int i = 0; i < MENU_ITEMS; i++) {
        if (i == MENU_UPDATE) right += "[Update] ";
        else right += std::string(sort_labels[i]) + "  ";
    }
    int menu_x = std::max(30, cols - static_cast<int>(right.size()) - 1);
    cursor(1, menu_x);
    for (int i = 0; i < MENU_ITEMS; i++) {
        bool active = (i == menu_idx);
        if (active) reverse();
        if (i == MENU_UPDATE)
            std::cout << "[Update]";
        else {
            std::cout << sort_labels[i];
            if (active) std::cout << (sort_asc ? "↑" : "↓");
        }
        std::cout << "  ";
        if (active) reset();
    }

    int body_rows = rows - 2;
    int y = 2;

    for (int i = scroll; i < static_cast<int>(results.size()) && y <= body_rows + 1; i++, y++) {
        cursor(y, 1); clear_line();
        if (i == selected) reverse();
        highlight_print(results[i].filename, input, i == selected);
        if (i == selected) reset();
        std::cout << "  " << results[i].fullpath;
        if (results[i].size >= 1024) std::cout << " [" << (results[i].size >> 10) << "K]";
    }
    for (; y <= body_rows + 1; y++) { cursor(y, 1); clear_line(); }

    // Input line
    cursor(rows, 1); clear_line(); reverse();
    std::cout << " > " << input << " ";
    if (input.empty()) { reset(); std::cout << "|"; reverse(); }
    std::cout << " ";
    reset();
}

// ---- TUI main loop ----------------------------------------------------------

int ff::run_tui(const std::string& only_path) {
    // 加载 UI 配置（高亮色等）
    const char* home = std::getenv("HOME");
    std::string cfg_path = home ? std::string(home) + "/.config/peekfs/config.toml"
                                : "/tmp/flashfind-config.toml";
    auto cfg = ff::Config::load(cfg_path);
    g_hl_color = cfg.ui.highlight_color;

    if (!only_path.empty()) {
        std::cerr << "TUI standalone not supported. Start daemon first: fs --daemon\n";
        return 1;
    }
    // 自动拉起 daemon（如果没在运行）
    int fd = daemon_fd();
    if (fd < 0) {
        // Fork self with --daemon, wait for socket
        std::string self = std::filesystem::read_symlink("/proc/self/exe");
        pid_t pid = fork();
        if (pid == 0) {
            close(STDIN_FILENO); close(STDOUT_FILENO); close(STDERR_FILENO);
            execl(self.c_str(), self.c_str(), "--daemon", (char*)nullptr);
            _exit(1);
        }
        for (int i = 0; i < 40; i++) {
            usleep(250000);
            fd = daemon_fd();
            if (fd >= 0) { close(fd); fd = -1; break; }
        }
    }
    if (fd >= 0) close(fd);
    if (daemon_fd() < 0) {
        std::cerr << "Cannot connect to daemon.\n";
        return 1;
    }
    close(daemon_fd());

    std::signal(SIGWINCH, sigwinch_handler);
    term_raw(); atexit(term_restore);
    hide(); cls();

    std::vector<TuiEntry> results;
    std::string input, query, status = "Type to search...";
    int scroll = 0, selected = 0, rows = term_rows();
    SortCol sort_col = SortCol::NAME;
    bool sort_asc = true;            // A→Z
    int  menu_idx = static_cast<int>(SortCol::NAME);  // ←→ 选择位置
    bool dirty = true, running = true;
    int  debounce = 0;               // 100ms 防抖

    while (running) {
        if (g_resized) { g_resized = false; rows = term_rows(); dirty = true; }

        if (debounce > 0) {
            debounce--;
            if (debounce == 0 && query != input) {
                query = input;
                if (query.empty()) {
                    results.clear();
                    status = "Type to search...";
                } else if (daemon_search(query, results, sort_col, sort_asc)) {
                    status = std::to_string(results.size()) + " results";
                }
                selected = 0; scroll = 0; dirty = true;
            }
        }

        if (dirty) {
            rows = term_rows();
            render(results, scroll, selected, input, status, menu_idx, sort_col, sort_asc, rows);
            dirty = false;
            cursor(rows, static_cast<int>(input.size()) + 4);
        }

        char c;
        if (read(STDIN_FILENO, &c, 1) != 1) { usleep(10000); continue; }

        if (c == '\x1b') {
            char s[2];
            if (read(STDIN_FILENO, s, 1) != 1) { running = false; break; }
            if (s[0] == '[') {
                if (read(STDIN_FILENO, s + 1, 1) != 1) continue;
                if (s[1] == 'A') {                    // Up
                    if (selected > 0) selected--;
                    if (selected < scroll) scroll = selected;
                    dirty = true;
                } else if (s[1] == 'B') {             // Down
                    if (selected < static_cast<int>(results.size()) - 1) selected++;
                    if (selected >= scroll + rows - 2) scroll = selected - (rows - 3);
                    dirty = true;
                } else if (s[1] == 'C') {             // Right → next menu item
                    menu_idx = (menu_idx + 1) % MENU_ITEMS;
                    if (menu_idx != MENU_UPDATE) {
                        sort_col = static_cast<SortCol>(menu_idx);
                        if (!query.empty()) debounce = 1;
                    }
                    selected = 0; scroll = 0; dirty = true;
                } else if (s[1] == 'D') {             // Left → prev menu item
                    menu_idx = (menu_idx + MENU_ITEMS - 1) % MENU_ITEMS;
                    if (menu_idx != MENU_UPDATE) {
                        sort_col = static_cast<SortCol>(menu_idx);
                        if (!query.empty()) debounce = 1;
                    }
                    selected = 0; scroll = 0; dirty = true;
                } else if (s[1] == '5') {             // PgUp
                    read(STDIN_FILENO, s, 1);
                    selected = std::max(0, selected - (rows - 2));
                    scroll = std::max(0, scroll - (rows - 2));
                    dirty = true;
                } else if (s[1] == '6') {             // PgDn
                    read(STDIN_FILENO, s, 1);
                    int ceiling = static_cast<int>(results.size()) - 1;
                    selected = std::min(ceiling, selected + rows - 2);
                    scroll = std::min(ceiling, scroll + rows - 2);
                    dirty = true;
                }
            }
        } else if (c == '\t') {                       // Tab
            if (menu_idx == MENU_UPDATE) {
                // 触发 daemon 全量重扫
                if (g_stream) {
                    fputs("UPDATE\n", g_stream); fflush(g_stream);
                    char* lb = nullptr; size_t lc = 0;
                    getline(&lb, &lc, g_stream); free(lb);
                    status = "Update triggered";
                    if (!query.empty()) daemon_search(query, results, sort_col, sort_asc);
                }
            } else {
                sort_asc = !sort_asc;  // 切换升降序
                if (!query.empty()) debounce = 1;
            }
            dirty = true;
        } else if (c == '\n' || c == '\r') {          // Enter → 打开文件
            if (selected >= 0 && selected < static_cast<int>(results.size())) {
                cls(); show(); term_restore();
                const char* ed = std::getenv("EDITOR");
                pid_t pid = fork();
                if (pid == 0) {
                    if (ed) execlp(ed, ed, results[selected].fullpath.c_str(), (char*)nullptr);
                    execlp("xdg-open", "xdg-open", results[selected].fullpath.c_str(), (char*)nullptr);
                    execlp("vi", "vi", results[selected].fullpath.c_str(), (char*)nullptr);
                    _exit(1);
                }
                int st; waitpid(pid, &st, 0);
                term_raw(); hide(); cls(); dirty = true;
            }
        } else if (c == 127 || c == 8) {              // Backspace
            if (!input.empty()) { input.pop_back(); debounce = 3; dirty = true; }
        } else if (c >= 32 && c < 127) {              // Printable
            input += c; debounce = 3; dirty = true;
        }
    }

    cls(); show(); term_restore(); std::cout << "\n";
    if (g_stream) { fclose(g_stream); g_stream = nullptr; }
    return 0;
}
