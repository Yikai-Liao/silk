# unipar

MIT 许可的 C++20 统一并行计算与平台无关无栈异步 I/O 引擎，采用 **M+N 编译态深模块内核（`libunipar.a`）+ 零系统头/零 Highway 污染超薄公共头文件（`include/unipar/unipar.hpp`）** 架构，同时提供一键合并的单头文件 `unipar.hpp` 分发形式。

- **单一平台无关内核，零 `io_uring` 锁死**：仅硬件并行依赖标准系统线程（`std::thread`），协程异步流式 I/O 基于统一非阻塞状态机、三阶代差推测式用户态完成流水线与轻量级分片就绪/完成原语（macOS/BSD `kqueue`、Linux `epoll`、Windows `IOCP`、POSIX `poll`），在跨平台保持一致的 SOTA 吞吐与亚毫秒尾延迟。
- **点号优先（Dot-First）与管道（`|`）等价互操作**：数据并行（SIMD 归约、内积、重尾分片窃取）、无栈协程流协议（`flow<T>`、零子帧分配 `io::op<T>`、内联协作 `co::compute`）与崩溃隔离共享内存进程池（`shm_buffer` + `isolated<&kernel>()`）共享同一调度与错误代数。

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

`unipar::run` 等待完整协议（含取消传播与协程帧回收）并返回 `result`。普通 `co_await` 自动沿调用链零分配传播 `unipar::error`，`unipar::attempt` 将错误捕获为局部 `result`。`io::socket_ref{fd}` 启用直通非阻塞 socket 快速路径，`io::read_then_write` / `io::write_then_read` 与 `co::read_then_write` / `co::write_then_read` 在单次等待描述符内完成双阶段收发。`co::compute(fn)` 在工作线程上协作唤醒空闲窃取者后直接在寄存器内联执行，避免跨核缓存搬运。

通过 `UNIPAR_ISOLATED_KERNEL(kernel)` 注册崩溃隔离开销分摊内核，在 `main` 入口调用 `if (auto code = unipar::worker_main(argc, argv)) return *code;`，随后即可通过 `unipar::par(shards).isolated<&kernel>().collect()` 在零拷贝共享内存（`unipar::shm_buffer<T>` / `unipar::shm_span<const T>`）上执行单轮次批量隔离计算，子进程崩溃（如 `SIGSEGV`）自动隔离为 `fault_kind::worker_crashed` 并拉起替补进程。

## Apple M4 同机实测（8 线程，macOS `arm64`，`kqueue` 后端）

编译环境：AppleClang 21 (`-O3 -mcpu=native`)、Go `1.27.1 darwin/arm64`、GCC 16 (`-O3 -mcpu=native -fopenmp`)。

| 负载场景 | `unipar` v4 (`kqueue`) | 重构前基线 (v3.1) | Go 1.27.1 | GCC-16 OpenMP |
| :--- | :--- | :--- | :--- | :--- |
| **W1** `512 float` 平方归约 | **`17.5–18.9 ns/op`** | `18.8–22.4 ns/op` | `370.6–470.9 ns/op` | `563.3–682.3 ns/op` |
| **W2** `16M float` 向量内积 | **`1.38–1.58 ms` (`97.4 GB/s`)** | `1.55–1.96 ms` | `2.16–3.33 ms` | `1.64–2.69 ms` |
| **W3** `4096` 重尾不均任务 | **`5.43–5.61 ms`** | `5.42–6.06 ms` | `5.67–6.88 ms` | `5.32–6.14 ms` |
| **W4** `512` 连接 `200k` Ping-Pong | **`303k–491.6k ops/s` (`731 µs` P50)** | `79.2k–90.6k ops/s` (`4,128 µs`) | `269k–316k ops/s` (`1,845 µs`) | N/A |
| **W5** `256` 流 I/O+CPU + `8` 探针 | **`275k–295.9k req/s`** | `77.2k–98.5k req/s` (`15.8 ms` P99) | `251k–274k req/s` | N/A |
| **W7** `50k` 并发挂起定时器内存 | **`137.0 B/task`** | `231.7 B/task` | `~2,778.9 B/task` | N/A |
| **W8** `1M` 倾斜聚合 + Top-32 | **`582M–762M rows/s`** | `452M–608M rows/s` | `435M–572M rows/s` | `543M–698M rows/s` |
| **W9** 分片流式批量 RPC + 心跳 | **`186k–211.3k req/s`** | `57.0k–61.1k req/s` | `185k–198.1k req/s` | N/A |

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
