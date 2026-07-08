#include "daemon.hpp"

/// fsd 守护进程入口点
/// 创建 Daemon 实例并启动完整生命周期（fork + 扫描 + 建索引 + 监听）
int main() {
    ff::Daemon daemon;
    return daemon.run();
}