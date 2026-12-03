# 验证矩阵

原生基准与 Linux x86_64 门禁运行于 AMD Ryzen 7 8845H。正式门禁使用 Debian 12 工具链和 Google Highway 1.0.3。测试命令与输出见对应日志。

| Gate | 工具链与执行 | 证据 |
|---|---|---|
| 1 | GCC 12，`-O3 -march=native -Wall -Wextra -Werror`，原生 io_uring 与 AVX3，1 和 8 个工作线程 | [日志](../artifacts/gates/gate-1.log) |
| 2 | Clang 16，ASan、UBSan、LSan，1 和 8 个工作线程 | [日志](../artifacts/gates/gate-2.log) |
| 3 | Clang 16，TSan，1 和 8 个工作线程 | [日志](../artifacts/gates/gate-3.log) |
| 4 | GCC 12 AArch64 静态 ELF，QEMU 执行，epoll 与 NEON | [日志](../artifacts/gates/gate-4.log) |
| 5 | GCC 12 RV64 静态 ELF，QEMU 执行，epoll 与 Highway 标量 | [日志](../artifacts/gates/gate-5.log) |
| 6 | MinGW-w64 GCC 12 POSIX，链接 Winsock、PSAPI、Synchronization，生成 Windows x64 PE32+ | [日志](../artifacts/gates/gate-6.log) |

`test_all.cpp` 检查 100,003 元素的双语法归约、无协程关键字的并发读链、混排行为与递归协议、失败帧的逆序析构、超时后复用连接及单线程条件下 8 路 C 回调重入。进程测试让两条请求真实触发 SIGSEGV，并检查同一宿主中剩余请求成功以及后续请求能够执行。QEMU 信号提示来自这两个有意触发的子进程；测试禁用 core 文件写入。

补充验证包括 Linux i686 和 ARMv7 的 QEMU 实跑、C++26 合并单头实跑、CMake/CTest 及 `-fno-exceptions`。Windows PE 还在 Wine 上以 1 和 8 个工作线程通过 IOCP 测试。Wine 和 QEMU 验证了对应运行路径。Windows、macOS、ARM 与 RISC-V 都没有原生物理机验证记录。弱内存序代码的实机验证范围为当前 Linux x86_64 主机。

- [Windows Wine 输出](../artifacts/gates/wine.log)
- [补充验证日志目录](../artifacts/gates)

## 复现

```bash
docker build -f scripts/Dockerfile.gates -t silk-gates:bookworm .
docker run --rm --security-opt seccomp=unconfined \
  -v "$PWD:/work" -w /work silk-gates:bookworm bash -lc '
    mkdir -p build/hwy-bookworm
    cp -a /usr/include/hwy build/hwy-bookworm/
    scripts/gates.sh 1 2 3 4 5 6
  '
```

容器需要允许 io_uring 系统调用才能满足 Gate 1 的原生后端要求。TSan 若在初始化时报告虚拟地址空间映射冲突，需要记录运行环境和退出状态并在兼容环境复跑。
