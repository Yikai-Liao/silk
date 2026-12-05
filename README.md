# unipar

MIT 许可的 C++20 统一并行计算与平台无关无栈异步 I/O 引擎，采用 **M+N 编译态深模块内核（`libunipar.a`）+ 零系统头/零 Highway 污染超薄公共头文件（`include/unipar/unipar.hpp`）** 架构，同时提供一键合并的单头文件 `unipar.hpp` 分发形式。

- **单一平台无关内核，零 `io_uring` 锁死**：仅硬件并行依赖标准系统线程（`std::thread`），协程异步流式 I/O 基于统一非阻塞状态机、三阶代差推测式用户态完成流水线与轻量级分片就绪/完成原语（macOS/BSD `kqueue`、Linux `epoll`、Windows `IOCP`、POSIX `poll`），在跨平台保持一致的 SOTA 吞吐与尾延迟。
- **点号优先（Dot-First）与管道（`|`）等价互操作**：数据并行（SIMD 归约、内积、重尾分片窃取）、无栈协程流协议（`flow<T>`、零子帧分配 `io::op<T>`、协作计算卸载 `co::compute`）与崩溃隔离共享内存进程池（`shm_buffer` + `isolated<&kernel>()`）共享同一调度与错误代数。

```cpp
#include <unipar/unipar.hpp>

auto dot = unipar::par(values).map([](float x) { return x * x; }).sum();
auto pipe = values | unipar::par | unipar::map([](float x) { return x * x; }) | unipar::sum();

auto received = unipar::par(sockets).read(4096)
    .timeout(std::chrono::milliseconds(50))
    .map([](std::span<const std::byte> packet) { return packet.size(); })
    .sum();
```

`received` 的类型是 `unipar::result<std::size_t>`。显式添加 `.ignore_errors()` 后，终端忽略读取失败并返回值。链借用左值范围，持有右值范围。浮点 `sum()` 与 `dot()` 启用私有编译的 Google Highway 多累加器 SIMD 内核；通用 `reduce(init, fn)` 按输入顺序左折叠。

```cpp
unipar::flow<> read_message(unipar::native_handle fd) {
    std::array<std::byte, 128> header{};
    auto n = co_await unipar::io::read_exact(fd, header);
    consume(std::span(header).first(n));
}
```

`unipar::run` 等待完整协议（含取消传播与协程帧回收）并返回 `result`。普通 `co_await` 自动沿调用链零分配传播 `unipar::error`，`unipar::attempt` 将错误捕获为局部 `result`。`io::socket_ref{fd}` 启用直通非阻塞 socket 快速路径，`io::read_then_write` / `io::write_then_read` 与 `co::read_then_write` / `co::write_then_read` 在单次等待描述符内完成双阶段收发。`co::compute(fn)` 在无排队压力时直接内联执行，在存在并发 I/O 或到期定时器时自动卸载至可窃取 SPMC 队列并在完成后按原点亲和恢复。

通过 `UNIPAR_ISOLATED_KERNEL(kernel)` 注册崩溃隔离开销分摊内核，在 `main` 入口调用 `if (auto code = unipar::worker_main(argc, argv)) return *code;`，随后即可通过 `unipar::par(shards).isolated<&kernel>().collect()` 在零拷贝共享内存（`unipar::shm_buffer<T>` / `unipar::shm_span<const T>`）上执行单轮次批量隔离计算，子进程崩溃（如 `SIGSEGV`）自动隔离为 `fault_kind::worker_crashed` 并拉起替补进程。

## Apple M4 同机交错实测（8 线程，macOS `arm64`，`kqueue` 后端，零 `io_uring`）

编译环境：AppleClang 21 (`-std=c++2b -O3 -mcpu=native`)、Rust `1.100.1` (`RUSTFLAGS="-C target-cpu=native"`, `rayon 1.12.0`, `tokio 1.54.1`)、Go `1.27.1 darwin/arm64`、GCC `16.2.0` (`-O3 -mcpu=native -fopenmp`)。所有框架在同一二进制参数契约与交错采样（Interleaved Blocks，9 次正式采样取 Median / P95）下严格核对 64 位结果校验和；`std-coro` 基线见 `benchmarks/cpp/std_coro.hpp`（纯 C++20 `<coroutine>` 对称转移 + `std::jthread` + `std::latch` + 分片 `kqueue`）。

### 并行计算与数据归约（`unipar` vs C++20 `std-coro` vs `Rayon` vs `OpenMP` vs `Go`）

| 负载场景 | `unipar` v4.0 | C++20 `std-coro` | Rust `Rayon` 1.12 | GCC-16 `OpenMP` (guided) | `Go` 1.27.1 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **W1** `512 float` 平方归约 (`ns/op` ↓) | **`17.61` (`37.41` P95)** | `24,801.81` | `288.62` | `577.55` (`567.06` static) | `487.34` |
| **W2** `16M float` 向量内积 (`ms` ↓ / `GB/s` ↑) | **`1.58 ms` (`84.9 / 99.8 GB/s`)** | `1.53 ms` (`87.5 GB/s`) | `1.74 ms` (`77.2 GB/s`) | `1.72 ms` (`77.9 GB/s`) | `2.65 ms` (`50.7 GB/s`) |
| **W3** `4096` 重尾不均任务 (`ms` ↓) | **`6.09` (`7.43` P95)** | `6.28` (`7.72` P95) | `7.44` (`10.73` P95) | `6.33` (`7.55` P95) | `5.86` (`8.92` P95) |
| **W8** `1M` 倾斜聚合 + Top-32 (`M rows/s` ↑) | **`510.0M` (`587.6M` P95)** | `478.3M` (`549.5M` P95) | `431.5M` (`539.2M` P95) | `478.6M` (`497.2M` P95) | `420.3M` (`467.6M` P95) |

### 协程调度、异步流式 I/O 与混合负载（`unipar` vs C++20 `std-coro` vs `Tokio` vs `Tokio+Rayon` vs `Go`）

| 负载场景 | `unipar` v4.0 (`kqueue`) | C++20 `std-coro` (`kqueue`) | Rust `Tokio` 1.54 | `Tokio + Rayon` 双池 | `Go` 1.27.1 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **W0** `50k` 三层协程派发与重调度 (`ns/task` ↓) | **`178.77` (`5.59M/s`)** | `717.37` (`1.39M/s`) | `430.96` (`2.32M/s`) | N/A | `600.25` (`1.67M/s`) |
| **W4** `512` 连接 `200k` Ping-Pong (`ops/s` ↑ / P50 ↓) | **`392.5k` (`465.8k` P95) / `591.8 µs`** | `173.7k` / `1,796.7 µs` | `353.7k` (`389.2k` P95) / `1,319.3 µs` | N/A | `303.4k` / `1,672.5 µs` |
| **W5** `256` 流 I/O+40µs CPU + `8` 探针 (`req/s` ↑ / P99 ↓) | **`86.2k` (`105.6k` P95) / `4,104 µs`** | `87.5k` / `17,008 µs` | `107.5k` / `6,276 µs` | `80.3k` / `245 µs` | `102.8k` / `13,929 µs` |
| **W7** `50k` 并发 1h 协程定时器内存 (`B/task` ↓) | **`138.61 B`** | `150.73 B` | `258.87 B` | N/A | `2,785.28 B` |
| **W9** `64` 流分片 TCP RPC + 心跳 (`req/s` ↑ / P99 ↓) | **`128.8k` (`136.6k` P95) / `15.38 ms`** | `133.8k` / `23.55 ms` | `135.8k` / `22.56 ms` | `129.3k` / `15.13 ms` | `134.0k` / `21.77 ms` |

## 构建与测试

```bash
cmake -S . -B build/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/cmake -j
ctest --test-dir build/cmake --output-on-failure
```

单头文件更新与门禁验证：

```bash
python3 scripts/amalgamate.py   # 生成根目录单头文件 unipar.hpp
scripts/gates.sh 1 2 3 4 5 6    # 运行跨编译器 / Sanitizer / 交叉编译门禁
```

## 文档索引

- [架构设计详解 (`ARCHITECTURE.md`)](ARCHITECTURE.md)
- [实现边界与接口审计](docs/api-audit.md)
- [门禁记录](docs/validation.md)
- [Linux 十种负载对照报告](docs/performance.md)
