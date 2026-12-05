# unipar 并行与异步场景实测

## 实验口径

在 AMD Ryzen 7 8845H 上用 `taskset` 选定 8 个物理核心，每核一个逻辑 CPU。线程池和子进程共用同一掩码。主机 governor 为 `powersave`，采样期间主机还有其它活动。Boost.Asio 使用 Boost 1.92。每个框架和负载组合预热 5 次，正式采样 20 次。W6 和 W10 在同一驱动进程内重复采样，unipar 的工作进程池保持常驻，fork + pipe 每个分片各启动一个子进程。W7 每个样本使用独立进程，其余负载每个框架每次最多连续采集 5 个样本，并轮换测量顺序。

图中条长表示 20 次实测的中位数，竖线标记 nearest-rank P95。W4 的 RTT P50、W5 和 W9 的探针 P99、W8 的分片服务 P95、W10 的波次延迟 P95 均先在每次采样内计算，再跨 20 次采样汇总。吞吐看较大值，时间和内存看较小值。所有 Rust、Go、C++ 样本均通过相同的 CPU 掩码和进程超时包装器运行。

- [主机、工具链和可执行文件 SHA-256](../artifacts/optimization/benchmarks/host.txt)
- [样本与正确性校验](../artifacts/optimization/benchmarks/samples.csv)
- [汇总数据](../artifacts/optimization/benchmarks/summary.csv)
- [每次运行的命令、标准输出和退出码](../artifacts/optimization/benchmarks/run.log)
- [原始输出与统计复核](../artifacts/optimization/benchmarks/verification.txt)
- [分片大小与 socket 路径的选择试跑](../artifacts/optimization/policy-ab.log)
- [六道门禁](optimization-validation.md)

## 执行与状态所有权

```mermaid
flowchart LR
    A["pipe_chain"] --> B["内联循环与 Highway"]
    A --> C["有界读取窗口"]
    A --> D["共享映射与分片进程通道"]
    B --> E["共享执行器"]
    F["flow / all / run"] --> E
    C --> G["工作线程本地 io_uring"]
    E <--> G
    C --> H["epoll、kqueue、IOCP"]
    H --> E
    D --> I["独立内核与崩溃检测"]
    I --> D
```

同步映射、筛选和归约共用输入遍历。连续浮点归约与内积走 Highway 四累加器，任意标量 lambda 使用融合循环。非交换归约保留输入顺序。在支持 io_uring 的 Linux 上，工作线程驱动自己的 ring。在 Heartbeat 检查 CQ 中的新事件，续体进入该工作线程的就绪队列。回调内部调用 `run` 时，替补线程可以接管被钉住的逻辑工作槽。每个槽管理自己的阻塞和替补计数。

每次交换使用一个 I/O 请求串起两段传输，保留同一绝对截止时间。超时提交异步取消后，原 I/O 的 CQE 确认内核已释放缓冲区，框架才恢复等待者。有限等待使用 `IORING_ENTER_EXT_ARG`。子进程直接读取共享映射，父进程持有允许处理的分片区间。批次进度让父进程知道 crash 前已完成的分片，进程退出后按通道补建子进程。 [Linux io_uring_enter](https://www.man7.org/linux/man-pages/man2/io_uring_enter.2.html)

独立审查复现了替补线程提前退出的死锁，并推动修复了部分入队失败时的帧所有权、持控制锁调用用户代码及 W10 异常后无法退出的等待。AGY CLI 的 `gemini-4-carbon-low` 提议按轮收割 CQE、将原 I/O 完成作为回收边界并给 RPC 设置请求窗口。两轮对照试跑之后，异步交换保留原生 ring 的批量路径。固定节拍探针从计划发起时刻计时，包含调度排队时间。 [Carbon 建议](../artifacts/optimization/carbon.md) · [第二轮路径对照](../artifacts/optimization/exchange-ab.log)

## 负载

- **W1–W3 同步并行。** W1 重复 100,000 次 512 个 float 的平方归约，unipar 使用显式 SIMD 的 `map(unipar::square)`。W2 的内积读取两个 16,777,216 元素的 float 数组，带宽按两个输入数组的总字节数计算。W3 在固定排列的 4,096 个任务中放置 205 个长任务，使用一致的 64 位校验。unipar 在 W3 采用单任务最小粒度，在 W8 采用两个分片的最小粒度。
- **W4 纯 I/O。** 512 对非阻塞 socketpair 完成 200,000 次 64 B 往返，各次采样校验回复和请求数。报告吞吐与样本内 RTT P50。
- **W5 I/O 与 CPU。** 256 条流各做 128 次“读 128 B、SplitMix64、写 64 B”。所有框架共用本轮校准的轮数。8 条探针流在上一个响应返回后等待 1 ms，每条最多发起 128 次。RTT 从开始发送计到收到回复。保留负载活跃时发起的探针，包括负载结束后才收到的响应。各实现的纳入数量随运行时长与闭环节奏变化，表中列出采样范围。 [SplitMix64 校准](../artifacts/optimization/benchmarks/calibration.txt)
- **W6 进程崩溃恢复。** 256 个 256 KiB float 分片中有 2 个真实触发 SIGSEGV。两组并发度一致，fork + pipe 对照逐分片复制正文。两组校验同样的故障位置和同样的健康结果。
- **W7 常驻任务内存。** 在独立进程内比较运行时初始化后和提交 50,000 个一小时定时器后的 `VmRSS`。liburing 直接提交内核定时器，其内核分配在进程 RSS 的测量边界之外。
- **W8 倾斜聚合与 Top-K。** 对 1,048,576 条记录过滤并归一化，按 2,048 个键聚合，再稳定选出前 32 名。128 个分片等长，键频率偏斜，部分记录需额外归一化。吞吐涵盖分片、合并和排序，分片服务 P95 计量分片本地工作的耗时。
- **W9 TCP 批量 RPC。** 64 条 loopback TCP 连接各处理 64 个变长请求。客户端每批最多发起 8 个请求，写端刻意分段，系统可能合并写入。4 个额外的客户端半关闭在截断位置，服务端必须拒绝。计时到最后一个正常客户端与截断处理全部结束。8 条心跳每 1 ms 各计划发起一次，统计计划发起时间落在负载期内的探针，并从计划时间算到收到响应。
- **W10 双缓冲文件摄取。** 将 128 个 4–128 KiB 的 tmpfs 文件分成 8 批，每批 16 个。读取生产者可在隔离进程处理当前批时填充另一缓冲区。一个批次从得到空位到交还空位都计入在途数量。只要申请时两个空位都被占用，就记一次背压。报告总耗时与每批准入到结果可见的 P95。每轮有 8 批，nearest-rank P95 因此取其中最慢的一批。对照组采用相同的两级窗口、并发阻塞读和逐文件 fork + pipe。校验 126 个摘要与 2 个真实崩溃。

## 实测观察

W1 的 unipar 显式 SIMD 路径中位数为 **13.9 ns/op**。W2 为 **2.66 ms**、**50.50 GB/s**，耗时中位数为该组最低。W3 的 unipar 重尾调度为 **4.18 ms**，该组最快中位数为 OpenMP guided 的 **3.96 ms**。

W4 的 unipar 中位吞吐为 **3,005,900 ops/s**，位列该组首位。W5 的 unipar 中位吞吐为 **157,528 req/s**。liburing 的吞吐中位数最高，为 **167,636.35 req/s**。unipar 的探针 P99 中位数为 **165 µs**，在该组最低。

W6 的 unipar 和 fork + pipe 均完成 **254/256** 个分片。unipar 的中位数为 **7.54 ms**，对照为 **33.53 ms**。耗时 P95 分别为 **8.05 ms**与 **34.40 ms**。W7 中 unipar 的进程 RSS 净增量为 **255.5 Bytes/task**，Tokio 为 **387.9**，Go 为 **2,778.9**。

W8 的 unipar 实测 **297,729,778 rows/s**，该组最高值为 Rayon 的 **360,287,113.32 rows/s**。OpenMP static 的分片服务 P95 中位数最低，为 **134.16 µs**。W9 的 unipar 实测 **143,659 req/s**，探针 P99 中位数为 **3,593.05 µs**。Tokio 的吞吐中位数最高，为 **203,609.21 req/s**，Boost.Asio 的探针 P99 中位数最低，为 **1,539.71 µs**。W10 的 unipar 为 **20.40 ms**，fork + pipe 为 **39.04 ms**。unipar 的准入至交付 P95 中位数最低，为 **9.10 ms**。

## 适用范围

排名适用于这里的实现版本、机器、CPU 掩码和输入。W5 和 W9 的探针调度语义不同，原版 W5 还采用另一组 SplitMix64 校准。新的 W10 阶段重叠与旧的两阶段屏障是不同的工作负载。架构与接口的剩余边界记录在[接口审计](api-audit.md)和[优化验证](optimization-validation.md)。

## W1 变换归约

![Map/reduce latency](../artifacts/optimization/benchmarks/charts/w1.svg)

| 框架 | 样本数 | ns/op Median / P95 |
|---|---:|---:|
| unipar | 20 | 13.905 / 20.034 |
| Rayon | 20 | 309.959 / 320.460 |
| oneTBB | 20 | 368.492 / 383.541 |
| Taskflow | 20 | 4,652.010 / 4,822.882 |
| OpenMP static | 20 | 680.120 / 715.450 |
| OpenMP guided | 20 | 684.122 / 726.094 |
| Go | 20 | 311.741 / 324.422 |

## W2 向量内积

![Dot product time](../artifacts/optimization/benchmarks/charts/w2.svg)

| 框架 | 样本数 | ms Median / P95 | GB/s Median / P95 |
|---|---:|---:|---:|
| unipar | 20 | 2.658 / 2.744 | 50.501 / 51.843 |
| Rayon | 20 | 2.860 / 2.924 | 46.934 / 48.891 |
| oneTBB | 20 | 2.850 / 3.488 | 47.091 / 49.922 |
| Taskflow | 20 | 2.916 / 3.070 | 46.022 / 47.691 |
| OpenMP static | 20 | 2.862 / 3.147 | 46.898 / 49.438 |
| OpenMP guided | 20 | 2.888 / 4.914 | 46.469 / 49.597 |
| Go | 20 | 2.878 / 2.972 | 46.629 / 48.799 |

## W3 重尾分片

![Heavy-tailed scheduling time](../artifacts/optimization/benchmarks/charts/w3.svg)

| 框架 | 样本数 | ms Median / P95 |
|---|---:|---:|
| unipar | 20 | 4.175 / 4.761 |
| Rayon | 20 | 4.180 / 4.767 |
| oneTBB | 20 | 4.126 / 5.460 |
| Taskflow | 20 | 4.589 / 5.002 |
| OpenMP static | 20 | 5.279 / 6.068 |
| OpenMP guided | 20 | 3.962 / 5.700 |
| Go | 20 | 4.259 / 4.867 |

## W4 纯 I/O

![Socket ping-pong throughput](../artifacts/optimization/benchmarks/charts/w4.svg)

| 框架 | 样本数 | ops/s Median / P95 | RTT P50 (µs) Median / P95 |
|---|---:|---:|---:|
| unipar | 20 | 3,005,899.652 / 3,558,437.162 | 162.651 / 169.389 |
| Tokio | 20 | 1,299,153.059 / 1,363,586.509 | 379.249 / 388.241 |
| Boost.Asio | 20 | 778,616.994 / 791,497.910 | 647.499 / 660.122 |
| liburing | 20 | 2,836,401.065 / 2,921,311.168 | 176.773 / 179.167 |
| Go | 20 | 1,204,082.503 / 1,244,572.575 | 411.374 / 418.507 |

## W5 I/O + CPU

![Mixed work throughput](../artifacts/optimization/benchmarks/charts/w5.svg)

![I/O probe RTT](../artifacts/optimization/benchmarks/charts/w5-probes.svg)

| 框架 | 样本数 | req/s Median / P95 | Probe P99 (µs) Median / P95 | 每次探针样本范围 |
|---|---:|---:|---:|---:|
| unipar | 20 | 157,528.330 / 162,313.303 | 164.850 / 372.130 | 1024–1024 |
| Tokio | 20 | 145,166.287 / 167,437.919 | 3,102.719 / 3,950.215 | 432–536 |
| Tokio + Rayon | 20 | 146,865.124 / 149,383.949 | 486.977 / 1,077.367 | 816–997 |
| Boost.Asio | 20 | 148,651.094 / 151,921.980 | 1,909.273 / 2,259.262 | 456–520 |
| liburing | 20 | 167,636.348 / 171,505.393 | 1,664.303 / 3,921.660 | 514–944 |
| Go | 20 | 147,730.378 / 152,296.005 | 4,496.147 / 6,330.924 | 683–753 |

## W6 崩溃隔离

![Crash isolation time](../artifacts/optimization/benchmarks/charts/w6.svg)

| 框架 | 样本数 | ms Median / P95 | Survival (%) Median / P95 |
|---|---:|---:|---:|
| unipar | 20 | 7.542 / 8.048 | 99.219 / 99.219 |
| fork + pipe | 20 | 33.526 / 34.402 | 99.219 / 99.219 |

## W7 定时器常驻内存

![Resident memory per timer](../artifacts/optimization/benchmarks/charts/w7.svg)

| 框架 | 样本数 | Bytes/task Median / P95 |
|---|---:|---:|
| unipar | 20 | 255.549 / 257.638 |
| Tokio | 20 | 387.891 / 389.202 |
| Boost.Asio | 20 | 1,079.214 / 1,086.751 |
| liburing | 20 | 17.449 / 17.449 |
| Go | 20 | 2,778.931 / 2,813.706 |

## W8 倾斜聚合与 Top-K

![Skewed group-by and top-K throughput](../artifacts/optimization/benchmarks/charts/w8.svg)

| 框架 | 样本数 | rows/s Median / P95 | Shard service P95 (µs) Median / P95 |
|---|---:|---:|---:|
| unipar | 20 | 297,729,777.900 / 352,903,561.493 | 138.736 / 149.622 |
| Rayon | 20 | 360,287,113.316 / 467,906,025.756 | 136.502 / 314.723 |
| oneTBB | 20 | 313,882,110.457 / 391,855,526.594 | 138.560 / 150.944 |
| Taskflow | 20 | 318,917,331.803 / 390,911,381.948 | 138.075 / 142.167 |
| OpenMP static | 20 | 146,972,299.165 / 477,151,188.400 | 134.162 / 139.022 |
| OpenMP guided | 20 | 150,673,101.435 / 237,618,018.593 | 140.649 / 155.502 |
| Go | 20 | 269,721,080.000 / 312,783,863.968 | 168.702 / 292.981 |

## W9 TCP 批量 RPC

![Fragmented TCP RPC throughput](../artifacts/optimization/benchmarks/charts/w9.svg)

![Scheduled TCP probe latency](../artifacts/optimization/benchmarks/charts/w9-probes.svg)

| 框架 | 样本数 | req/s Median / P95 | Scheduled probe P99 (µs) Median / P95 | 每次探针样本范围 |
|---|---:|---:|---:|---:|
| unipar | 20 | 143,659.386 / 183,306.899 | 3,593.053 / 4,276.259 | 168–280 |
| Tokio | 20 | 203,609.210 / 217,661.938 | 13,170.466 / 16,908.810 | 144–208 |
| Tokio + Rayon | 20 | 172,660.724 / 186,370.069 | 8,815.802 / 15,659.105 | 176–256 |
| Boost.Asio | 20 | 121,222.387 / 128,379.160 | 1,539.713 / 2,551.141 | 256–312 |
| Go | 20 | 181,171.459 / 196,154.632 | 14,728.828 / 18,915.191 | 168–232 |

## W10 隔离文件摄取

![Isolated ingestion makespan](../artifacts/optimization/benchmarks/charts/w10.svg)

| 框架 | 样本数 | ms Median / P95 | Wave admission-to-delivery P95 (ms) Median / P95 | 等待空位次数 Median | 在途批次数 Max |
|---|---:|---:|---:|---:|---:|
| unipar | 20 | 20.399 / 22.864 | 9.105 / 11.116 | 3.0 | 2 |
| fork + pipe | 20 | 39.039 / 41.577 | 10.135 / 11.273 | 6.0 | 2 |
