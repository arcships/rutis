# FTLC 自动调度与异步 I/O

[English](auto.en.md) · [原始测量](auto-measurements.json) · [上版手动标记实验](async.md)

这里记录第一版自动调度。`measure_auto.py` 仍构建当时的对照版本。当前 `build.py --auto` 默认包含[扩展异步 I/O 和锁等待](extended.md)，编译器目录为 `target/ftlc/preempt/extended/auto/async`。

Windows x64，FTLC 0.4.27。在 Rutis Core 里启用这个实验只需要一个构建选项 `--auto`。原有的 `--async` 仍可用于对照。常规 FTLC、CMake、常驻编译和热重载构建路径保持原样。

## 开发者看到什么

**宿主开发者**可以在仓库根目录运行以下命令。源码和引导工具链与[原有实验](README.md)相同。构建脚本会在 `target/ftlc/preempt/auto/async` 生成独立 FTLC。

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --test
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/io_bench.cpp
.\target\ftlc\preempt\rutis-preempt.exe tcp 128 1
python -B cpp/preempt/measure_auto.py --rounds 3
```

最后一条命令输出 `target/ftlc/preempt/auto-measurements.json`。其中两个回归测试打印以下结果。

```text
PASS pread/pwrite offsets and EOF, nonblocking recv, event and socket timeouts, peer EOF, 12 cancellations
PASS 30 automatic migrations with affinity checks
```

**插件开发者**继续使用普通 C++ 函数、`read`、`write`、`recv` 和 `send`。多个源文件使用 `--source` 加入构建。自动模式没有 `Plugin::native_migratable` 字段。混用旧标记会得到以下错误。

```text
build.py: error: --auto takes ordinary --source units, without --compute or --plugin
```

```powershell
python -B cpp/preempt/build.py --auto --workers 1 --spares 0 --entry cpp/preempt/async_bench.cpp --source cpp/preempt/compute.cpp
.\target\ftlc\preempt\rutis-preempt.exe compute
```

对上面的例子，编译器审计输出包含以下两行。前端会先生成循环检查，最终保留的异步抢占范围以链接时的 `rutis async` 行为准。

```text
rutis leaf crunch eligible=1
rutis async crunch 63 bytes
```

## 自动判定与边界

- [编译器](auto_compiler.py)根据源文件位置排除 Rutis 的 `cpp/src`、`cpp/include` 和调度器本身。对项目源码和头文件里的循环先插入检查，保留候选循环所在的函数边界，在优化后检查 IR。只有不含其他调用、TLS 访问和不支持的系统操作，且满足 x64 后端限制的叶函数才能去掉普通轮询。取消所需的可抛出检查保留。PE 中最多记录 256 个范围，超出后保留轮询。最终生成机器码时如果后端额外引入了调用，构建会中止。
- 一个回调开始时允许迁移。编译器在检测到用户 TLS、直接外部导入、部分线程 API 或原始函数指针路径时插入指令，把本次调用固定在线程上。FTLC 的普通互斥锁和中断帧临时禁止迁移。异常槽随协程保存。只有已挂起并发布的栈才可被其他工作线程窃取。此策略依赖可见的源码与运行时检查，不能证明第三方库内部、任意内联汇编和传入的 TLS 指针对线程无依赖。
- [Windows 运行时](io_hooks.inc)对 FTLC 描述符上的普通阻塞套接字读写使用 [WSARecv](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsarecv) 和 [WSASend](https://learn.microsoft.com/en-us/windows/win32/api/winsock2/nf-winsock2-wsasend) 的重叠 I/O。非阻塞描述符、带特殊消息标志或显式目标地址的调用保留原路径。文件 `pread/pwrite` 用[单独打开的重叠句柄](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-reopenfile)，保持原文件位置。无法重新打开时回退。磁盘驱动和打开句柄的步骤仍可能同步执行。
- [完成通知](io.inc)使用 Windows [一次性注册等待](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-registerwaitforsingleobject)。直接导入的 `WaitForSingleObject` 只有事件句柄和非零等待时间会走该路径，避免由其他线程取得原生互斥锁。取消已提交的 I/O 时调用 [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)，直到完成通知到达才允许释放栈上缓冲区。注册失败时会请求取消并同步收尾。
- 本版没有转换任意 DLL 内部调用、原生 Winsock 导入、同步管道、普通磁盘顺序读写、连接建立、DNS 和原生锁等待。它们仍可能占住工作线程并耗尽备用线程。Windows 线程池也会使用进程线程。测试中的零备用仅指 Rutis 没有创建补偿线程。

## 三轮对照

Intel Core Ultra X7 358H，16 个逻辑处理器，Windows 11 x64。使用 [measure_auto.py](measure_auto.py) 和 [io_bench.cpp](io_bench.cpp) 对真实 Rutis Core 进行进程隔离测试。各列为三轮独立统计的中位数。名称依次表示模式、等待类型、并发插件数和每条连接的回显次数。legacy 使用旧版手动调度器，1 个工作线程、最多 4 个备用。auto 和 parallel 分别使用 1 和 4 个工作线程，均禁止备用。

预热 50 次后，先让插件停在读操作或 Windows 事件上，再测独立插件首次响应时间。旧版线程用尽时，只有 5 个调用能进入等待。随后 350 毫秒不发送请求，再连续调用独立插件 400 毫秒。P99、每秒调用次数和 CPU 核数只统计持续调用窗口。内存和进程总线程快照在释放等待之前采样。TCP 使用 FTLC 在本机回环上实现的 socketpair，释放后逐字节校验回显。表中服务吞吐与网络回显吞吐分别计量。

| 配置 | 已进入 | 首次 ms | P99 µs | 次/秒 | 总线程 | 备用 | 工作集 MiB | 私有提交 MiB | CPU 核 | 超时 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| legacy/tcp/0/1 | 0 | 0.007 | 19.2 | 128591 | 6 | 0 | 6.18 | 26.07 | 0.86 | 0/3 |
| auto/tcp/0/1 | 0 | 0.007 | 21.8 | 128569 | 6 | 0 | 6.20 | 26.07 | 0.98 | 0/3 |
| legacy/tcp/1/1 | 1 | 6.481 | 21.5 | 129661 | 7 | 1 | 6.64 | 34.37 | 0.86 | 0/3 |
| auto/tcp/1/1 | 1 | 0.015 | 20.0 | 124397 | 6 | 0 | 6.59 | 26.14 | 0.86 | 0/3 |
| legacy/event/5/1 | 5 | 1002.281 | — | 0 | 10 | 4 | 5.54 | 47.05 | — | 3/3 |
| auto/event/5/1 | 5 | 0.017 | 19.6 | 125056 | 5 | 0 | 6.22 | 26.13 | 0.94 | 0/3 |
| legacy/tcp/128/1 | 5 | 1004.895 | — | 0 | 10 | 4 | 6.61 | 47.21 | — | 3/3 |
| auto/tcp/128/1 | 128 | 0.026 | 20.3 | 127396 | 6 | 0 | 8.13 | 30.23 | 0.86 | 0/3 |
| auto/event/128/1 | 128 | 0.021 | 21.8 | 118959 | 6 | 0 | 7.59 | 30.09 | 0.74 | 0/3 |
| auto/tcp/256/40 | 256 | 0.012 | 19.7 | 128531 | 6 | 0 | 9.55 | 34.37 | 0.78 | 0/3 |
| parallel/tcp/256/40 | 256 | 0.030 | 25.8 | 98517 | 9 | 0 | 9.70 | 47.29 | 2.03 | 0/3 |

- 256 条连接每轮回显 10,240 次，共提交 20,480 次重叠 I/O。单工作线程完成回显耗时 221.9 毫秒，4 个工作线程耗时 204.3 毫秒，后者发生 6653 次栈迁移。每轮结束时在途请求均为零。单工作线程测试释放前有 1095 个进程句柄，关闭后为 71 个。
- 调度器会记住整队都在等待 I/O 的状态，直到收到完成、取消、到期或新栈发布通知。[优化前的中间版本](auto-before-queue.json)在 256 个等待下每秒响应约 29,402 次，最终版本为 128531 次。这是两次实验的观测结果，期间也改进了候选循环的内联处理。
- [计算测试](compute.cpp)不含调度标记。单工作线程分别运行 1 个和 16 个计算任务，两组共记录 4398 次异步中断，轮询和备用线程均为零。普通服务 P99 分别为 1353.9 和 1459.2 微秒。计算结果全部复算通过。
- [迁移回归](auto_migration.cpp)另用原生锁阻塞首个工作线程，允许 1 个备用。30 次都成功跨线程重抛异常，持锁、TLS 和外部调用的协程保持在原线程。用时中位数 7.282 毫秒，包含检测和线程创建。[I/O 回归](io_checks.cpp)覆盖超时、非阻塞、取消、文件偏移和 EOF。

以下是 FTLC 以 -O3 -j4 --cache=off 编译和链接整个 C++ 库与同一个 I/O 基准程序的开销。首次引导编译器另计。

| 模式 | 墙钟 ms | CPU ms | 峰值工作集 MiB | 峰值提交 MiB | 程序 MiB |
|---|---:|---:|---:|---:|---:|
| legacy | 657.3 | 1921.9 | 434.7 | 588.6 | 3.274 |
| auto | 662.4 | 1812.5 | 435.3 | 591.1 | 3.282 |
| parallel | 668.2 | 1921.9 | 434.8 | 589.2 | 3.284 |
