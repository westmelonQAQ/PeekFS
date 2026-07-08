# PeekFS — 设计文档

## 概述

Linux 终端实时文件搜索工具，毫秒级全盘搜索，类似 Windows Everything 的终端版。

**动机**：`find` 太慢，`mlocate` 不实时，`FSearch` 依赖 GUI，`fzf` 只是前端。缺少一个终端原生、实时索引、毫秒级搜索的工具。

## 架构（当前实现）

```
用户输入
  ├── fs <kw>       → Unix socket → daemon  → Index.search() → 输出
  ├── fs --daemon   → exec fsd    → 后台常驻
  └── fs --only ... → Scanner     → Index         → 输出 (standalone)

daemon 内部：
  Scanner(全盘扫) → Index(排序+锁) → Watcher(实时更新)
                       ↑                  ├── inotify (6553 活跃目录)
                       └──────────────────├── mtime 轮询 (其余目录, 1h 全覆盖)
                                          └── fs --update (手动全量)
```

### 扫描

- 手动递归 `directory_iterator`（不用 `recursive_directory_iterator`，每个目录错误隔离）
- 读 `/proc/mounts`：**全部挂载点做边界**（防止穿入 /proc、/sys、9p、NFS），**白名单做扫描起点**（ext4/xfs/btrfs/f2fs/zfs/exfat/vfat/ntfs/hfs/fuse 等本地文件系统）
- 符号链接收入索引但不递归（防循环）
- 跳过 `/proc`、`/sys`、`/dev`、`/run`（硬编码路径）

### 索引（Index）

```
vector<FileEntry>              按 filename 大小写不敏感排序
unordered_map<fullpath, index>  O(1) 查找（remove / upsert）
shared_mutex                   读共享锁（并发搜索）、写独占锁（insert/remove/build）
```

| 操作 | 复杂度 | 94 万文件实测 |
|------|------|------|
| `search_prefix` 二分 | O(log n + k) | ~1ms |
| `search_substr` 线性 | O(n) | ~15ms |
| `insert` 二分+移位 | O(n) | 低频事件，可接受 |
| `remove` map 查找+移位 | O(n) | 同上 |

**为什么用有序数组而非 Trie**：子串搜索是主要场景，Trie 不支持；有序数组内存紧凑、cache 友好，mlocate 验证了 20 年的成熟方案。300 万文件以内不需要额外索引结构。

### 实时更新（Watcher v2）

**双态模型**：有 watch / 没 watch（砍掉了三态 ACTIVE/PASSIVE/DORMANT）。

**Watch 分配 — 分层排序**（无权重，无浮点）：

```
排序键 = (importance_group, heat_group, file_count)
         ↑ 升序            ↑ 降序       ↑ 降序

importance_group:
  0 = 用户空间(/home, /root) 且 7 天内修改过
  1 = 用户空间 或 7 天内修改过
  2 = 其他

heat_group:
  2 = hot (heat ≥ 10, ~4 次搜索命中)
  1 = warm (heat ≥ 3)
  0 = cold
```

每 60 秒重新排序，前 6553 名获得 inotify watch。搜索热度每 5 分钟衰减为 ×0.95。

**三层保鲜**：

| 层 | 机制 | 覆盖 | 延迟 |
|------|------|------|------|
| 1 | inotify 实时事件 | 6553 活跃目录 | 毫秒级 |
| 2 | mtime 轮询 + diff（增删都对） | 其余 ~9 万目录，1h 全覆盖 | ≤1h |
| 3 | `ff --update` 手动全量 | 全部 | 即时 |

**搜索热度传播**：搜索命中目录 +10 heat（衰减后实际 +3），父目录 50%，祖父目录 25%。不传播兄弟。

**溢出兜底**：`IN_Q_OVERFLOW` → 全局 dirty → mtime 轮询加速到 1s 一批。

**异步 UPDATE**：客户端立即返回 OK，后台线程执行全扫+建索引，不阻塞搜索。

### Daemon

```
fsd 生命周期：
  fork（父进程立即返回 0.002s）
  → 子进程: setsid + PID 文件 + 信号处理
  → 全盘扫描 + 建索引 + 启动 Watcher
  → Unix socket 监听
  → accept_loop（每客户端一个线程）
```

- 重复启动检测（PID 文件）
- SIGTERM/SIGINT 优雅退出（清理 socket + PID 文件）
- 协议：`FLASHFIND/1`，文本行分隔

## 功能路线（已完成）

### 阶段一：命令行原型 ✓

全盘扫描 → 建索引 → 前缀/子串/多关键词搜索 → 输出。零外部依赖，纯 C++17。

### 阶段二：实时更新 ✓

- inotify + mtime 轮询双层保鲜
- 双态 watch 管理（分层排序）
- 搜索热度祖先传播
- daemon 模式（fork + Unix socket + 多线程）
- Index 线程安全（shared_mutex）+ O(1) remove
- 溢出兜底 + 异步 UPDATE

实际代码量：~2,700 行（含 daemon + 客户端 + watcher）。

## 功能路线（未完成）

三个产物共享一个 daemon（`ffd`）：

```
fsd ──── 共享后端（扫描 + 索引 + watcher + socket）
  ├── fs       终端版（CLI + 简易 TUI + 过滤/排序/配置），零依赖
  └── ff-gui   GUI 版（FLTK 静态链接），Everything 级体验，零运行时依赖
```

### 阶段三（Part A）：终端版增强

按实现顺序排列：

| # | 功能 | 说明 | 行数 |
|------|------|------|------|
| A1 | TOML 配置文件 | `~/.config/peekfs/config.toml`，永久排除目录、自定义 watch 策略、颜色主题 | ~150 |
| A2 | `--type` 过滤 | 按扩展名：`--type cpp,py,h` | ~50 |
| A3 | `--since / --before` | 按修改时间：`--since 1h`、`--before 2025-01-01` | ~80 |
| A4 | `--larger / --smaller` | 按文件大小：`--larger 10M`、`--smaller 1K` | ~50 |
| A5 | `--sort` | 按名称/大小/时间排序 | ~80 |
| A6 | `--exclude` | 命令行排除目录：`--exclude node_modules,.git` | ~60 |
| A7 | 简易 TUI | ANSI 转义码手搓：输入行 + 结果列表 + 高亮匹配 + 上下滚动，零依赖 | ~800 |

总计 ~1,300 行，约 3-4 天。

**TUI 方案**：自绘 ANSI 转义序列（零依赖）。功能精简——输入框、即时搜索、结果列表、高亮匹配、↑↓ 选择、Enter 打开文件、Esc 退出。不做 FTXUI 是因为保持二进制即插即用。

### 阶段四（Part B）：FLTK GUI 版

```
ff-gui:
  ├── 输入框 + 实时搜索
  ├── 表格列表（文件名/路径/大小/时间列，可点击排序）
  ├── 筛选按钮（类型/时间/大小，对应 Part A 的过滤参数）
  ├── 右键菜单（打开文件/打开所在文件夹/复制路径）
  └── 状态栏（索引条目数 / watch 数 / 最后更新）
```

- **FLTK 1.3.x**：轻量 C++ GUI 库，源码 ~5M，静态链接后二进制 ~5M
- CMake `FetchContent` 拉取源码编译，不需要系统安装 FLTK
- 通过 Unix socket 连接 `ffd`，不走独立扫描
- 零运行时依赖（与终端版理念一致）

### 远期展望（讨论过，未实施）

- **持久化索引**：shutdown 写盘 → startup 秒开（94 万文件 15s → 1s）
- **n-gram 索引**：300 万文件+ 级别子串搜索加速（trigram 倒排）
- **mmap 增量写盘**：定时 checkpoint，daemon 崩溃不丢索引

## 资源实测

| 指标 | 设计目标 | 94 万文件实测 (eMMC) | 17 万文件实测 (WSL ext4) |
|------|------|------|------|
| 首次扫描 | 3-5s (SSD) | 15s | 0.6s |
| 内存 | ~150MB (100 万) | ~180MB | ~34MB |
| 前缀搜索 | <1ms | ~1ms | ~0.3ms |
| 子串搜索 | <15ms | ~15ms | ~5ms |
| daemon 启动 | — | 0.002s | 0.002s |

## 核心设计决策

1. **有序数组而非 Trie**：子串搜索是主场景，数组简单且 cache 友好
2. **纯内存索引**：不写磁盘，启动重建，内存换速度（远期可选持久化）
3. **同时匹配 filename + fullpath**：比 Everything 更灵活
4. **手动递归替代 recursive_directory_iterator**：每个目录错误隔离
5. **双态替代三态**：有 watch / 没 watch，分层排序替代加权评分
6. **白名单选目标 + 全量挂载点做边界**：不穿透虚拟/网络文件系统
7. **零外部依赖**：纯 C++17 + POSIX，即插即用
8. **只索引文件名/路径**：不索引文件内容，保持轻量

## 竞品

- [Everything](https://www.voidtools.com/) — Windows，NTFS MFT 索引
- [FSearch](https://github.com/cboxdoerfer/fsearch) — Linux GUI
- [mlocate](https://pagure.io/mlocate) — 需手动 updatedb
- [fzf](https://github.com/junegunn/fzf) — 交互前端，依赖 find
- [fd](https://github.com/sharkdp/fd) — find 替代品，无索引
