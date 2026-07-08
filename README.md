# PeekFS

- 一个Linux 终端即时文件搜索工具。

- 利用inotify监视事件，搭配mtime 轮询和热度机制，实时更新。
## 快速开始

```bash
# 1. 下载并安装
curl -fsSL <release-url>/fs -o fs
chmod +x fs && ./install.sh

# 2. 搜索
例：
fs main.cpp
fs cpp --sort time --since 1h
TUI搜索：
fs                
```
零依赖，无需 root。`fs` 首次运行自动拉起后台服务。

### TUI

```bash
fs                       # 启动交互界面

[time↑]  size   name   [Update]    ← → 切换 | Tab 触发
↑↓ 浏览 | Enter 打开文件 | Esc 退出
```

### 命令行

```bash
fs 关键词               # 子串搜索（匹配文件名）
fs key1 key2            # AND 搜索（同时包含）
fs --prefix CMake        # 前缀搜索（二分查找，更快）
fs --type cpp,py         # 按扩展名过滤
fs --since 1h            # 最近 1 小时内修改
fs --sort time:desc      # 按修改时间倒序
fs --larger 10M          # 大于 10MB 的文件
fs --exclude build,.git  # 排除目录
fs --stats               # 查看 daemon 状态
fs --update              # 强制全量重扫
fs --only /tmp keyword   # 独立模式（不启动 daemon）
```



## 安装

### 用户级

```bash
./install.sh
# 重新打开终端即可
```

脚本把 `fs` 复制到 `~/.local/bin/` 并写入 PATH。

### 静态编译

```bash
cmake -DSTATIC_BUILD=ON .. && make -j$(nproc)
# 产物 build/fs 可拷到任何 x86-64 Linux 运行
```

## 配置

`~/.config/peekfs/config.toml`（首次运行自动生成）：

```toml
[scan]
# 扫描时永久跳过的目录名
exclude = ["node_modules", ".git", "__pycache__"]

[watch]
# 始终监控的目录
pin = []
# 永不监控的目录
exclude = []
# inotify 上限（0 = 自动读取 /proc）
max_watches = 0

[ui]
theme = "dark"
# 关键词高亮色（空 = 自动），示例："1;33"（亮黄）、"1;32"（亮绿）
highlight_color = ""
```

## 从源码构建

```bash
git clone <repo-url>
cd peekfs
mkdir build && cd build
cmake .. && make -j$(nproc)
```

## 架构

```
fs（单一二进制）
  ├── CLI 模式     解析参数 → 连接 daemon → 过滤 → 输出
  ├── TUI 模式     ANSI 转义码，实时搜索，键盘导航
  └── Daemon 模式  全盘扫描 → 索引构建 → inotify 监控
                    → mtime 轮询 → Unix socket 服务

fsd（轻量 daemon 入口，供 systemd 服务文件使用）
```

## 许可

MIT
