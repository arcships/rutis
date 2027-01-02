# FTLC 异步抢占与工作窃取

[English](async.en.md) · [原始数据](async-measurements.json) · [原轮询调度器](README.md)

新版 [自动调度和异步 I/O](auto.md) 省去了手动标记。本页保留 `--async` 对照组。

Windows x64 上的可选实验，基于 FTLC 0.4.27 和 Rutis C++ Core。常规 FTLC、CMake、常驻编译和项目热重载仍走各自的构建路径。编译脚本在 `target/ftlc/preempt/async` 构建独立的编译器及运行时，保留已安装的工具链。

## 开发者看到什么

**宿主开发者**在仓库根目录运行以下命令。需要与[轮询版本](README.md)相同的 FTLC 源码和编译器。对照测试还会加载 Windows 自带的 `winsqlite3.dll`。

```powershell
python -B cpp/preempt/build.py --async --test --workers 1 --spares 0
python -B cpp/preempt/measure_async.py --rounds 3
```

第一条跑原有循环、异常、取消和退出清理用例。第二条包括跨线程迁移回归、编译测量和运行时对照，输出写入 `target/ftlc/preempt/async-measurements.json`。以下是其中一条成功输出。

```text
PASS 30 cross-thread resumes with rethrow and affinity checks
```

**插件开发者**用 `--plugin` 标记通常需要轮询的代码。对独立、经过审查的纯计算文件使用 `--compute`。以下示例让无轮询循环和普通服务共用一个工作线程，禁止备用线程。

```powershell
python -B cpp/preempt/build.py --async --workers 1 --spares 0 --entry cpp/preempt/async_bench.cpp --plugin cpp/preempt/async_bench.cpp --compute cpp/preempt/compute.cpp
.\target\ftlc\preempt\rutis-preempt.exe compute
```

本次编译的审计输出中包含以下两行。链接器会跳过已消除、折叠共享或不符合要求的函数。如果给了 `--compute` 却没有可用的机器码范围，编译会失败。单个函数是否获准以 `rutis async` 行为准。

```text
rutis leaf crunch eligible=1
rutis async crunch 63 bytes
```

```text
ftlc: error: no interruptible Rutis compute leaves
```

**插件维护者**通过 `plugin.native_migratable = true;` 允许挂起后跨线程恢复。默认关闭，同一插件代内仍串行。即使默认关闭，不同调用也可能分配到不同线程。依赖原生 TLS、线程绑定句柄或外部锁所有权的回调应保留默认值。健康调用超过 Core 默认时限时，调用者收到 `native call timed out`。

## 运行机制与限制

- [编译器补丁](async_compiler.py)在 IR 和 x64 代码生成阶段筛选显式选定文件中的叶函数，排除普通调用、除原子读外的系统操作、显式 AVX-512 目标和 setjmp 等路径。链接器写入最多 256 段地址。文件级选择依赖人工审查，无法证明代码的可重入性。计算文件应保持独立，避免持锁、外部回调、隐式线程依赖和自定义汇编。普通插件继续使用原有循环检查。
- [中断入口](interrupt.inc)复用 FTLC 的 Windows 寄存器保存与恢复代码。每个活跃池有一个监控线程，使用高精度单次计时器。只有命中表内指令的已登记工作线程才会转入调度器。中断帧固定在原线程直至恢复，不从任意指令处抛出取消异常。异步中断只保证让出执行机会，永久循环仍需要自身停止条件或原有安全点取消路径。`--quantum` 默认 250 微秒，实际中断延迟还受计时器和系统调度影响。
- [调度器](scheduler.inc)为每个工作线程保存队列。只有切回调度栈后才发布挂起栈。其他线程可窃取新任务和允许迁移的就绪栈。队列操作由池内互斥锁保护。FTLC 为六个异常槽生成指向协程存储的地址，避免优化器跨挂起缓存旧线程的异常地址。任意用户 TLS 仍属于原生线程，见 [Windows Fiber 语义](https://learn.microsoft.com/en-us/windows/win32/procthread/fibers)。
- 受管插件中的 FTLC `std::mutex` 竞争者挂起后按 250 微秒目标间隔重试，持有者在解锁前禁止迁移。退出清理也遵循该规则。`sleep_for` 和 `sleep_until` 通过协程定时等待。对未改造的同步原语、条件变量或外部库的锁，调度器不能推断持有者，也无法打破死锁。
- 若超过 6 毫秒没有切回且有人等待运行，池可按需增加工作线程。默认 4 个基础工作线程、最多 4 个备用线程，另有监控线程和宿主所有者。备用线程在池内复用。第三方 DLL 和系统等待仍占原线程，CPU 密集型 DLL 仍会消耗 CPU。已有栈若被绑定在阻塞线程上，也要等该线程返回。上限耗尽时可能超时。需要强制终止、故障隔离或不受信任代码时，应使用独立进程。

这里借鉴了 Go 对[可抢占位置](https://go.dev/src/runtime/preempt.go)和[阻塞期间调度容量](https://go.dev/src/runtime/proc.go)的区分。该实验使用 Windows Fiber，当前没有 Go 的可增长栈、通用栈图或外部代码强制取消能力。

## 实测结果

Intel Core Ultra X7 358H，16 个逻辑处理器，Windows 11 x64。每种配置分别运行 3 轮，表中取各轮指标的中位数。每个进程启动真正的 Rutis Core，预热 50 次后启动阻塞任务。首个请求单独计时，随后 350 毫秒无请求，接着 400 毫秒连续调用独立插件的 `ping`。P99 只统计持续调用阶段。CPU 列用整个进程的 CPU 时间除以墙钟时间，分别表示无请求和连续调用两个阶段占用的逻辑核数。短窗口中读数为零可能来自进程计时精度。工作集和私有提交量在解除阻塞前读取。超时后测试释放阻塞源并检查服务恢复。

`polling` 是旧版单工作线程对照。`interrupt` 使用单工作线程且禁止备用线程。`pool` 允许最多 4 个备用线程。`parallel` 使用 4 个工作线程且禁止备用线程。所有新版配置另有一个监控线程。备用列是该轮实际创建的备用线程数。

| 配置与负载 | 首次 ms | P99 µs | 次/秒 | 无请求 CPU | 连续调用 CPU | 工作集 MiB | 私有提交 MiB | 备用 | 超时 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| polling/idle | 0.008 | 21.0 | 126302 | 0.00 | 0.66 | 6.12 | 25.91 | 0 | 0/3 |
| polling/poll | 0.519 | 313.1 | 3924 | 0.94 | 0.94 | 5.32 | 25.94 | 0 | 0/3 |
| polling/compute | 1006.361 | — | 0 | 0.98 | — | 5.29 | 25.90 | 0 | 3/3 |
| polling/sleep | 75.867 | 25667.0 | 41 | 0.00 | 0.00 | 5.29 | 25.93 | 0 | 0/3 |
| polling/mutex | 1012.442 | — | 0 | 0.00 | — | 5.29 | 25.90 | 0 | 3/3 |
| polling/sqlite | 1004.218 | — | 0 | 0.98 | — | 6.07 | 26.05 | 0 | 3/3 |
| polling/event | 1008.094 | — | 0 | 0.00 | — | 5.28 | 25.90 | 0 | 3/3 |
| polling/srw | 1005.759 | — | 0 | 0.00 | — | 5.29 | 25.91 | 0 | 3/3 |
| interrupt/idle | 0.008 | 26.1 | 110869 | 0.00 | 0.86 | 6.15 | 26.11 | 0 | 0/3 |
| interrupt/poll | 0.521 | 326.9 | 3925 | 0.98 | 1.05 | 5.46 | 26.14 | 0 | 0/3 |
| interrupt/compute | 1.403 | 1732.5 | 945 | 1.03 | 0.98 | 5.45 | 26.14 | 0 | 0/3 |
| interrupt/sleep | 0.027 | 22.9 | 119204 | 0.00 | 0.98 | 6.26 | 26.14 | 0 | 0/3 |
| interrupt/mutex | 0.016 | 22.1 | 123576 | 0.00 | 0.74 | 6.25 | 26.14 | 0 | 0/3 |
| interrupt/storm | 1.113 | 2057.9 | 898 | 0.98 | 1.01 | 5.62 | 26.61 | 0 | 0/3 |
| pool/sqlite | 6.774 | 22.1 | 135758 | 1.02 | 1.68 | 7.17 | 34.52 | 1 | 0/3 |
| pool/event | 6.956 | 21.8 | 127767 | 0.04 | 0.78 | 6.29 | 34.37 | 1 | 0/3 |
| pool/srw | 6.685 | 22.8 | 126215 | 0.00 | 0.90 | 6.29 | 34.36 | 1 | 0/3 |
| pool/events4 | 6.731 | 25.9 | 107334 | 0.00 | 0.82 | 6.31 | 47.09 | 4 | 0/3 |
| pool/saturated | 1010.913 | — | 0 | 0.00 | — | 5.60 | 47.09 | 4 | 3/3 |
| parallel/storm | 1.016 | 1633.9 | 1737 | 3.83 | 3.74 | 5.74 | 39.36 | 0 | 0/3 |

`poll` 是有轮询点的循环。`compute` 与 `storm` 分别为 1 个和 16 个没有轮询的计算任务，跨三种计算场景累计发生 12,413 次真实中断。每个任务退出后都用独立算法复算校验值。`sleep` 循环休眠 25 毫秒。`mutex` 和 `srw` 分别竞争 FTLC 的 `std::mutex` 和 Windows SRW 排他锁。`sqlite` 在系统 SQLite DLL 内执行递归查询。`event`、`events4` 和 `saturated` 分别有 1、4、5 个未触发事件等待。

[迁移测试](migration.cpp)在原线程被系统调用阻塞后，让另一个线程窃取可迁移的栈。在 30 次独立运行中，线程 ID 全部发生变化，异常重抛和持锁检查全部通过。从提交阻塞插件到另一线程恢复的中位时间为 7.008 毫秒，范围为 6.565 到 7.548 毫秒，包含检测和启动备用线程的时间。

[构建测量](measure_async.py)覆盖所有 Rutis C++ 库源文件和同一基准程序，使用 `-O3 -j4 --cache=off`，包含链接。表格不计首次构建私有 FTLC 的时间。

| 构建 | 墙钟 ms | CPU ms | 峰值工作集 MiB | 峰值提交 MiB | 程序 MiB |
|---|---:|---:|---:|---:|---:|
| polling | 700.8 | 2015.6 | 429.8 | 588.2 | 2.689 |
| interrupt | 707.1 | 1984.4 | 434.0 | 592.0 | 3.263 |
| pool | 709.5 | 2015.6 | 432.2 | 589.8 | 3.265 |
| parallel | 703.4 | 2015.6 | 433.9 | 621.0 | 3.265 |
