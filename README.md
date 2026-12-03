# Silk

MIT 许可的 C++20 头文件库，包含范围流水线、无栈 I/O 协议与共享内存进程隔离。公开入口为 `include/silk/silk.hpp`，也可将仓库根目录的 `silk.hpp` 与 Google Highway 头文件带入现有项目。

```cpp
#include <silk/silk.hpp>

auto dot = silk::par(values).map([](float x) { return x * x; }).sum();
auto pipe = values | silk::par | silk::map([](float x) { return x * x; }) | silk::sum();

auto received = silk::par(sockets).read(4096)
    .timeout(std::chrono::milliseconds(50))
    .map([](std::span<const std::byte> packet) { return packet.size(); })
    .sum();
```

`received` 的类型是 `silk::result<std::size_t>`。显式添加 `.ignore_errors()` 后，终端忽略读取失败并返回值。链借用左值范围，持有右值范围。并行执行的算子应能被多个线程同时调用。浮点 `sum()` 与 `dot()` 允许改变求和分组。通用 `reduce(init, fn)` 按输入顺序左折叠。

```cpp
silk::flow<> read_message(silk::native_handle fd) {
    std::array<std::byte, 128> header{};
    auto n = co_await silk::io::read_exact(fd, header);
    consume(std::span(header).first(n));
}
```

`silk::run` 等待协议并返回 `result`。普通 `co_await` 自动传播 `silk::error`，`attempt` 返回可局部检查的 `result`。`io::read` 与 `io::write` 可以短传输，`read_exact` 和 `write_all` 重试直至完成。描述符和借用的缓冲区应存活到调用返回。POSIX 的通用就绪回退应使用非阻塞流描述符。Windows 文件句柄应以 `FILE_FLAG_OVERLAPPED` 打开。交给 Silk 的 Windows 描述符须由 Silk 独占其 IOCP 关联。

`io::socket_ref{fd}` 让原生后端直接使用 socket 操作。`io::read_then_write` 和 `io::write_then_read` 将两段完整传输作为一个可加截止时间的 `flow<>`。已有协议内可用 `co::read_then_write` 或 `co::write_then_read` 复用当前帧，并检查返回的 `result<>`。`co::compute(fn)` 将 CPU 工作交给同一执行器，完成后恢复原协议。

通过 `SILK_ISOLATED_KERNEL(kernel)` 将可跨执行映像定位的内核注册一次。应用在 `main` 入口执行 `if (auto code = silk::worker_main(argc, argv)) return *code;`。随后调用 `silk::par(shards).isolated<&kernel>().collect()`。内核接收值类型参数，例如 `silk::shm_span<const float>`。其拥有者 `shm_buffer` 应保留至所有分片完成。自定义共享内存结构须显式通过 `enable_shm_type<T>` 准入，并保证字段不包含进程本地地址。

## 构建与复现

```bash
cmake -S . -B build/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/cmake
ctest --test-dir build/cmake --output-on-failure
```

测试入口使用 GNU `timeout -k 2s 30s`。`scripts/gates.sh 1 2 3 4 5 6` 重跑指定门禁。交叉编译时将 Highway 头文件放在 `build/hwy-bookworm/hwy`，或由交叉工具链提供目标依赖。

在 Linux 上安装 Google Highway、oneTBB、Boost.Asio、liburing、Go、Rust 与 GCC/OpenMP 后，执行以下命令。脚本获取固定版本 Taskflow，Rust 依赖由 `Cargo.lock` 锁定。

```bash
scripts/build-bench.sh
scripts/bench.py --out artifacts/optimization/benchmarks
python3 scripts/verify-bench.py artifacts/optimization/benchmarks
```

- [实现边界与架构审计](docs/api-audit.md)
- [门禁记录](docs/validation.md)
- [图表与实测报告](docs/report.md)
- [原始样本](artifacts/benchmarks/samples.csv)
- [十种负载的优化实测与图表](docs/performance.md)
