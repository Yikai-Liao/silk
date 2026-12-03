# 优化版验证

Linux 原生门禁和基准运行在 AMD Ryzen 7 8845H。六道门禁沿用 Debian 12 工具链与 Google Highway 1.0.3。测试入口统一使用 `timeout -k 2s 30s`。

| 门禁 | 工具链与执行 | 日志 |
|---|---|---|
| 1 | GCC 12，`-O3 -march=native -Wall -Wextra -Werror`，io_uring、AVX3，1 与 8 个工作线程 | [Gate 1](../artifacts/optimization/gates/gate-1.log) |
| 2 | Clang 16，ASan、UBSan、LSan，1 与 8 个工作线程 | [Gate 2](../artifacts/optimization/gates/gate-2.log) |
| 3 | Clang 16，TSan，1 与 8 个工作线程 | [Gate 3](../artifacts/optimization/gates/gate-3.log) |
| 4 | GCC 12 AArch64 静态 ELF，QEMU 执行，强制 epoll，Highway NEON | [Gate 4](../artifacts/optimization/gates/gate-4.log) |
| 5 | GCC 12 RV64 静态 ELF，QEMU 执行，强制 epoll，Highway 标量 | [Gate 5](../artifacts/optimization/gates/gate-5.log) |
| 6 | MinGW-w64 POSIX，链接 Winsock、PSAPI 和 Synchronization，生成 x64 PE32+ | [Gate 6](../artifacts/optimization/gates/gate-6.log) |

新增回归覆盖同一连接短读后继续交换、第二阶段超时后安全复用连接、同时从两个逻辑工作槽进入 C 回调、部分入队与异常完成、带非交换加法的顺序归约。Linux GCC 12 的可选槽位诊断通过显式发布分支解决。Windows PE 另在 Wine 上执行 IOCP 测试。合并头文件另以 C++26 编译并运行，GCC 12 对模块化头文件另做 `-fno-exceptions` 测试。 [Wine](../artifacts/optimization/gates/wine.log) · [单头](../artifacts/optimization/gates/single-header.log) · [无异常](../artifacts/optimization/gates/no-exceptions.log)

另直接验证了 W10 双缓冲窗口的失败路径。生产者等待空位时能响应消费者失败，消费者等待发布时能响应生产者失败，后续异常保留首个异常。 [窗口检查](../artifacts/optimization/gates/ingest-window.log)

原生实测覆盖 Linux x86_64。ARM64 与 RV64 使用 QEMU，Windows 使用 MinGW 链接及 Wine。macOS 的 kqueue 分支仍需原生验证，较早版的 i686、ARMv7 等验证记录保留在[原始门禁报告](validation.md)。

本地 Git 阶段记录包括工作槽与分片所有权收敛 `4d9209d`、跨框架交错采样 `83b8fb4`、新增混合场景 `539214b`、文件管线错误关闭 `6fda723`、原生 I/O 按批提交 `2346e55` 与严格 GCC 门禁修复 `4330b8f`。
