# unipar 架构与实测报告

## 运行与证据

实测主机为 AMD Ryzen 7 8845H。通过 `taskset` 选定逻辑 CPU 0、2、4、6、8、10、12、14，每个物理核心使用一个逻辑线程，掩码内 `nproc` 为 8。主机 governor 为 `powersave`，主机上还有其它活动。混合运行时的线程池共用同一物理亲和掩码。构建参数、CPU 拓扑、样本与标准输出可逐项核对。

- [主机与工具链](../artifacts/benchmarks/host.txt)
- [原始样本与校验值](../artifacts/benchmarks/samples.csv)
- [汇总 CSV](../artifacts/benchmarks/summary.csv)
- [每次执行的命令、输出与退出码](../artifacts/benchmarks/run.log)
- [样本与统计复核](../artifacts/benchmarks/verification.txt)

每个框架和负载组合预热 5 次，正式采样 20 次。Taskflow 的 W1 时间包含构建变换归约任务图的开销。Boost.Asio 使用 Boost 1.92。Median 用中位数，P95 用 nearest-rank，即第 `ceil(0.95 × n)` 个有序采样值。W4 每次运行记录 RTT 的 P50。W5 每次运行记录纯 I/O 探针 RTT 的 P99，汇总对这两个每次运行的统计量分别计算 Median 与 P95。图表条长为 Median，末端标记为 P95。

## 执行结构

```mermaid
flowchart LR
    A["pipe_chain"] --> B["同步范围与 Highway"]
    A --> C["有界读取窗口"]
    A --> D["分片进程通道"]
    B --> E["共享 CPU 执行器"]
    C --> F["原生 Reactor 分片"]
    F --> E
    D --> G["进程内核与共享映射"]
    G --> D
    H["flow / all / run"] --> E
    H --> F
```

小范围归约在调用线程执行。大范围由 Chase–Lev 队列分发栈上分片，另一路队列条目使用同一标记表示无栈帧。同步链在同一遍历中执行映射和过滤。Highway 的四累加器路径覆盖连续浮点数组求和、内积与显式 SIMD 映射过滤。任意标量 lambda 仍可融合。异步 read 后的标量算子在恢复线程执行。

Reactor 通过描述符稳定分片。Linux 使用原生 mmap io_uring，内核不可用时使用 epoll。macOS 和 Windows 分支分别使用 kqueue 与 IOCP。Linux 的 Heartbeat 可直接消费 CQ 完成。阻塞等待用 EXT_ARG，过期时提交取消，收到原操作 CQE 后才恢复等待者。共享内存的分片正文由子进程直接读取，控制通道传送命令和完成标记。检测到子进程退出后，父进程报告该分片失败并重新启动该通道的进程。

## 负载定义

- W1 重复 100,000 次 512 元素的平方求和。实现可使用各自的小任务直通路径。unipar 使用显式 SIMD 的 `map(unipar::square)`。W2 读取两个 16,777,216 元素的 `float` 数组，带宽按两个输入数组的总字节数除以耗时计算。
- W3 使用固定种子的 Fisher–Yates 排列选择 205 个长任务，其余 3,891 个短任务。三种语言检查相同的 64 位校验值。
- W4 将 200,000 次 64 B 往返分配到 512 条非阻塞 socketpair。W5 在 256 条流上各执行 128 次请求，读取 128 B、执行统一次数的 SplitMix64、写回 64 B。另有 8 条探针流，间隔至少 1 ms，各运行至多 128 次。统计只包含负载仍活跃时完成的探针。在各运行时内核上共用 C++ 的迭代次数，详见[本次校准](../artifacts/benchmarks/calibration.txt)。
- W6 处理 256 个 256 KiB 分片，其中 2 个真实触发 SIGSEGV。对照组按同一进程并发度运行逐分片 fork 和双向 pipe。存活率按成功分片数除以 256。分片填充在计时前完成。
- W7 每次测量使用独立进程，比较初始化后与 50,000 个一小时定时器提交后 `VmRSS` 的差值。原生 liburing 行只统计进程 RSS，其内核定时器与请求分配未计入 `VmRSS`。

## 实测观察

<!-- MEASURED_OBSERVATIONS -->

## 证据范围

[门禁结果](validation.md)覆盖指定的编译器、消毒器、QEMU 实跑和 PE32+ 链接。[公共接口审计](api-audit.md)记录未达到原规格的实现细节。W5 使用公开的 `flow` 进行双向 I/O，W6 用隔离链，W7 用运行时定时器。Rust 与 Go 在相关负载提供基础框架对照。跨框架运行采用各自原生 API，共享输入与校验规则。

- [Lê 等人的弱内存序工作窃取论文](https://fzn.fr/readings/ppopp13.pdf)
- [Linux io_uring_enter 与 EXT_ARG](https://www.man7.org/linux/man-pages/man2/io_uring_enter.2.html)
- [Google Highway 1.0.3 头文件](https://github.com/google/highway/blob/1.0.3/hwy/highway.h)
