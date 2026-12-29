# FTLC 单工作线程下的 I/O、锁和第三方调用

[English](extended.en.md) · [原始数据](extended-measurements.json) · [上一版自动调度](auto.md)

本页记录上轮实现。当前 `--auto` 已加入[第三方 DLL 导入的自动隔离、文件预读和自适应调度](adaptive.md)。`measure_extended.py` 仍用于复现本页的两版对照。

这是 Windows x64、FTLC 0.4.27 的实验构建。所有对照均在真实 Rutis C++ Core 里加载测试插件，经过插件生命周期和服务调用。没有使用 Rust 底座、业务 CLI 或部署在外部设备上的服务。

## 开发者看到什么

**宿主开发者**按[工具链说明](README.md)准备源码和编译器，在仓库根目录运行以下命令。构建器把[源代码补丁](extended_compiler.py)应用到独立 FTLC 源码树，生成 `target/ftlc/preempt/extended/auto/async/ftlc-preempt.exe`。常规 CMake 和常驻热重载构建保持原样。

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/extended_checks.cpp
.\target\ftlc\preempt\rutis-preempt.exe .\target\ftlc\preempt\scratch.bin
python -B cpp/preempt/measure_extended.py --rounds 3
```

第二条命令会创建或截断指定的测试文件。通过时输出

```text
PASS pipe EOF, shared cursor, append, handle reuse, refusal, foreign errors, 12 cancellations, shared accept, saturated queue, recursive ownership
```

[测量脚本](measure_extended.py)将编译资源、逐轮结果、源码哈希和中位数写入 `target/ftlc/preempt/extended-measurements.json`。工作负载释放后仍不能响应，基准会以状态 1 退出并输出 `recovery`。等待生命周期超时会输出 `lifecycle stalled`。

**插件作者**继续使用同步的 C++ 调用。对于编译器看不到内部实现的同步库，只有在允许换线程执行，且参数在返回前保持有效时，才使用以下写法。

```cpp
int result = 0;
rutis::blocking([&] { result = vendor_call(); });
```

函数返回时结果已经写回，异常会传回调用协程。排队时被撤销会抛出 `plugin cancelled`，提交失败会抛出 `foreign dispatch unavailable`。在受管协程外直接执行。不能把依赖线程局部状态、当前锁所有者或 UI 线程的调用随意转移。

## 实现与边界

- [FTLC Windows 运行库](extended_runtime.inc)把普通 `pipe()` 实现为一对本地、单实例、重叠模式的[命名管道](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-createnamedpipea)。[调度器](extended.inc)等待完成事件。取消读写时保留缓冲区和 OVERLAPPED 直到请求结束。原始 `CreatePipe`、继承的同步管道和直接导入的同步 `ReadFile/WriteFile` 在兼容路径上仍占用系统线程。
- 文件按描述符缓存异步句柄，关闭或替换时释放。按原生句柄串行处理游标读取、传输和提交，保留 `dup`、`lseek`、EOF 和追加语义。连续四次成功传输后给其他协程运行机会。已有完成结果直接取回，尚未完成才挂起。重开失败时转到后台同步调用。文件打开、首次重开、元数据、同步刷盘和异常清理仍可能耗时。不要在有请求未完成时关闭描述符或从外部并发移动游标。
- FTLC 名称解析使用 [GetAddrInfoExW](https://learn.microsoft.com/en-us/windows/win32/api/ws2tcpip/nf-ws2tcpip-getaddrinfoexw)。阻塞模式的 `connect/accept` 使用 [WSAEventSelect](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsaeventselect)，同一套接字上的等待者按顺序使用事件，退出时恢复模式。连接取消后调用方应关闭套接字。原本非阻塞的套接字和 Rutis 远程传输专用网络线程保留各自实现。
- FTLC 的 C++ 和 pthread 互斥锁可让出工作线程。直接导入的 Windows SRW 锁、临界区和 `WaitForSingleObject` 互斥量在原工作线程尝试获取，竞争时挂起。已适配的释放操作唤醒等待者，其他释放来源靠 12 ms 定时复查。递归所有权区分协程。测试要求同一个锁地址或句柄、配对调用且正确释放。未覆盖复制的内核句柄、初始所有权跨协程移交、多对象等待或任意条件变量。无法通过取消伪造获取成功，也无法解除业务死锁。
- 编译器按直接导入的 DLL、入口、参数数量及宽度选择适配器。已适配 `winsqlite3.dll` 的无显式回调 `sqlite3_exec` 和 `sqlite3_step`。要求[连接允许换线程](https://www.sqlite.org/threadsafe.html)，避免并发复用同一连接或依赖线程绑定的回调。两个系统线程池任务共用一个先进先出队列。排队任务可撤回，已进入库的任务必须返回或经库自身中断。长查询通过 `sqlite3_interrupt` 停止。两项永久阻塞会拖住后续外部任务，也可能拖住关闭。未知 DLL、间接调用和库内部系统调用没有通用改写保证。

## 测量方法

[主基准](extended_bench.cpp)在预热后测量独立服务 `fast.ping`，先记录首个响应，再用 350 ms 单独观察后台负载，最后用 400 ms 连续调用服务。首个请求超时后跳过吞吐采样，宿主释放阻塞源，检查所有任务结束及服务恢复。每项都在新进程中运行三次，交替执行两版，表中为各轮统计量的中位数。CPU 按整个进程消耗的逻辑核数计，线程数为负载期间的快照，非峰值。长查询和纯计算沿用[原基准](async_bench.cpp)，没有线程快照。

## 独立服务与进程资源

| 工作负载 | 旧版 P99 µs | 新版 P99 µs | 新版调用/秒 | 仅负载核数 | 加压核数 | 工作集 MiB | 私有 MiB | 线程数 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 无后台负载 | 21.0 | 21.3 | 123531 | 0.00 | 0.78 | 6.60 | 26.13 | 6 |
| 管道读 ×64 | 超时 | 20.1 | 125452 | 0.00 | 0.86 | 7.56 | 28.16 | 6 |
| 管道写 256 KiB | 超时 | 20.9 | 126901 | 0.00 | 0.90 | 6.82 | 26.17 | 6 |
| 原生同步管道 ×8 | 超时 | 23.0 | 114129 | 0.00 | 0.82 | 6.72 | 26.66 | 8 |
| 等待连接 | 超时 | 19.5 | 125610 | 0.00 | 0.74 | 7.00 | 26.20 | 6 |
| SRW ×64 | 超时 | 20.6 | 121347 | 0.00 | 0.82 | 7.21 | 28.10 | 6 |
| 临界区 ×16 | 超时 | 20.8 | 119859 | 0.00 | 0.90 | 6.76 | 26.63 | 6 |
| 互斥量 ×16 | 超时 | 20.4 | 122299 | 0.00 | 0.86 | 6.77 | 26.63 | 6 |
| SQLite 锁 ×8 | 超时 | 19.8 | 125121 | 0.00 | 0.94 | 8.14 | 27.34 | 8 |
| SQLite 长查询 | 超时 | 20.3 | 133506 | 0.98 | 1.88 | 7.12 | 26.46 | — |
| 64 KiB 回读 | 312.4 | 55.2 | 41875 | 1.03 | 1.05 | 6.23 | 26.16 | 6 |
| 16 MiB 顺序读写 | 351.1 | 272.8 | 6893 | 0.98 | 0.98 | 6.08 | 26.16 | 6 |
| 解析 localhost | 408.4 | 102.6 | 77422 | 1.38 | 1.80 | 9.70 | 27.92 | 12 |
| 回环建连和收发 | 766.1 | 663.8 | 5341 | 0.98 | 1.02 | 6.32 | 26.45 | 8 |
| 纯计算 | 1399.7 | 1406.7 | 957 | 1.03 | 1.01 | 5.46 | 26.16 | — |

## 未对独立服务加压时的后台吞吐

| 负载 | 旧版每秒 | 新版每秒 | 变化 |
|---|---:|---:|---:|
| 64 KiB 回读 | 142242 | 95412 | -32.9% |
| 16 MiB 顺序读写 | 231 | 225 | -2.5% |
| 解析 localhost | 10489 | 4600 | -56.1% |
| 回环建连和收发 | 3996 | 2281 | -42.9% |

## 应用全量编译

| 指标 | 旧版 | 新版 |
|---|---:|---:|
| 墙钟 ms | 673.71 | 686.05 |
| CPU ms | 1968.75 | 1875.00 |
| 峰值工作集 MiB | 444.52 | 445.16 |
| 峰值提交 MiB | 657.18 | 618.45 |
| EXE MiB | 3.32 | 3.35 |

Windows 11 x64，16 个逻辑处理器，FTLC 0.4.27，`-O3 -j4 --cache=off`。编译包括全部 `cpp/src/*.cpp`（基准替换 main）、调度器和链接，不含引导 FTLC。三次采样不足以断言小幅编译差异有统计意义。

## 如何解读

- 两版都用 1 个 Rutis 工作线程、0 个备用线程。上一版 45 次有 27 次在约 1 秒时超时，新版 45 次都响应。新版在原生同步管道和 SQLite 独占锁两个场景中各提交 8 项外部调用，2 项可执行、6 项排队。两项测试里进程线程数都从 6 增至 8。释放数据库独占锁后，8 项写入全部提交的中位耗时由 81.5 增至 121.4 ms。排队不保证外部任务本身更快。
- 仅负载核数和加压核数分别表示没有和有连续服务请求时的进程 CPU。0.00 受短窗口和 CPU 计时粒度影响。SQLite 长查询本身仍消耗约一核。名称解析循环的系统线程、CPU 和内存成本均上升。DNS 的吞吐测试只解析 `localhost`，连接测试使用 FTLC 在 Windows 上由本机 TCP 实现的 `socketpair`，每轮完成建连、接收连接、单字节传输和关闭。
- 两种文件循环都逐字节核对内容，前者重复覆盖同一块，后者分 64 次写入 256 KiB，再从头读回 16 MiB。表中的单位是完整循环。两项均未强制刷盘。六轮共 468,256 次返回 `ERROR_IO_PENDING`，立即检查时均已完成，`disk_waits` 为零。这里测得的是热缓存性能。
- 回归覆盖 105 项配置、架构、Promise、原生示例、生命周期、抢占及异常展开。扩展检查运行 10 次，包括 120 次管道和监听取消、共享游标、重复打开、同线程递归锁隔离、共享监听、SQLite 语句、后台队列占满时独立 I/O 和撤回排队任务。

## 首次顺序读取与补充检查

```powershell
python -B cpp/preempt/measure_first_read.py --dns
```

[补充脚本](measure_first_read.py)默认写入 `target/ftlc/preempt/first-read-measurements.json`。省略 `--dns` 可跳过一次外部名称解析。检查失败时可能输出 `readback mismatch` 或 `DNS failed`。见[逐次采样](first-read-measurements.json)。

先用无缓冲、写穿方式创建新的 64 MiB 文件，准备阶段不计时。随后插件用普通只读描述符按 64 KiB 顺序读到 EOF 并逐字节校验，同时持续调用独立服务。新版每轮 1,025 次读取提交中有 1,021 次走到注册等待。此方法降低了文件缓存的影响，设备缓存仍然存在。三轮中位数如下。

| 指标 | 旧版 | 新版 |
|---|---:|---:|
| 读完并校验 ms | 34.35 | 98.60 |
| 同期独立服务完成次数 | 177 | 9,929 |
| 独立服务 P99 µs | 528.8 | 33.4 |
| 工作集 MiB | 6.50 | 6.88 |
| 私有 MiB | 27.05 | 27.35 |

两版测量窗口随读取耗时变化，服务完成次数不能直接当作吞吐倍数。新版显著降低了服务尾延迟，同时文件任务本身耗时增至约 2.9 倍。附加测试完成 256 个 TCP 连接共 10,240 次收发、128 个事件等待，结束时没有挂起请求。对 `example.com` 的单次系统名称解析走了异步等待并成功返回。
