# Rutis 保存 C++ 源码到热重载的实测

[English](resident.en.md) · [使用和错误示例](../../docs/design-cpp-resident-2026-12-28.md) · [原构建基准](ftlc.md)

> 本文记录历史实验。复跑原命令请先[恢复快照](../archive/README.md)。现行维护范围见[切换说明](../../docs/design-cpp-transition-2026-12-31.md)。

从预编译包根目录启动，在编辑器里直接把 [transform.cpp](../archive/original/resident/example/transform.cpp) 的 `2 * x` 改成 `3 * x` 并保存。宿主会输出 `reloaded transform.cpp #3 eval(3)=9 eval(-2)=-6`。示例只需本地文件和一个可信开发宿主。

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

## 文件迭代

Windows 11 x64，Intel Core Ultra X7 358H，FTLC 0.4.27。每组先单独记录一次预热，再连续写盘 1,000 次。时间单位 ms，内存单位 MiB。P95 按秩向上取整。CPU 为宿主每轮均值。

| 保存文件 | 写盘中位 | 端到端中位 | P95 | 低于 10 ms | CPU | 峰值工作集 | 峰值提交 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| transform.cpp | 0.235 | 8.662 | 13.639 | 649 / 1000 | 4.08 | 17.56 | 49.21 |
| unavailable.cpp | 0.231 | 8.506 | 17.730 | 522 / 1000 | 4.03 | 17.42 | 49.21 |

[驱动](../archive/original/bench/ftlc_iteration.py)从生成本轮修改开始计时，包含写入并关闭文件、目录通知、合并连续事件、读取源码、内存编译链接、换版、分派验证、再次读盘核对、释放旧版和读取文本结果。没有模型推理、进程启动或完整回归。首轮分别为 14.45 ms 和 7.92 ms。系统负载和磁盘访问会影响尾部延迟。两组的中位数低于 10 ms，P95 均超过。

- 服务组每次改变 `state + x*2 + N` 中的 N。已有状态为 7。测试端每轮独立核对两次真实调用的结果。诊断组修改错误后缀并通过 `absent.get` 验证，末轮独立读回实际错误文本。基准使用现有管理通道设置初始状态、核对末轮状态和调用结果，源码只写入文件。独立运行测试还关闭了标准输入。
- 两组分别使用同一宿主完成所有修改，Windows Job Object 在编辑期间都记录了 0 个新增进程。行代号、实例状态保持不变。业务语义需要写断言或独立测试。宿主内置探针只验证分派和诊断路径。
- 目前支持配置旁的两个已登记文件，每次编译变化的完整文件。编译期间宿主同步等待。关闭后重启读取磁盘源码，插件运行状态不会跨重启保留。只使用可信代码。
- 先前在同一机器上用独立 EXE 重建相同服务函数的 21 轮对照，-O0 端到端中位数为 789.64 ms。以下历史追踪保留原始启动耗时的解释。新文件基准的原始记录为 `target/ftlc/measurements/files-resident.json` 和 `files-diagnostic.json`。

## 988 ms 里包含什么

原始 21 轮 `dev.json` 中编辑后编译链接中位数 143.882 ms，另开宿主验证 848.298 ms。逐轮合计后取中位数为 987.806 ms。各分段的中位数不能直接相加。

[启动追踪](ftlc_startup.py)在临时副本给 main 打点。Python perf_counter 和此版本 FTLC 的 CLOCK_MONOTONIC 在 Windows 上共用 QueryPerformanceCounter。每轮修改同一条诊断的编号，执行空配置的 `invoke absent.get []`，核对退出码和文本，然后立刻原样重跑。以下两组各 21 轮，单位为 ms，分别记录接入开发入口前后的普通构建。各轮首次启动波动很大，不能把两组差值归因于代码改动。

| 阶段中位数 | 追踪一 | 追踪二 |
| --- | ---: | ---: |
| 编译和链接 | 140.252 | 137.848 |
| 发起启动到 main | 694.037 | 1445.003 |
| 其中 Popen 返回前，已含在上一行 | 689.179 | 1441.548 |
| 解析参数 | 0.008 | 0.009 |
| 构造 Host | 0.042 | 0.038 |
| 读取和加载配置 | 0.175 | 0.168 |
| 调用、异常展开、打印错误 | 0.023 | 0.021 |
| 退出和收集结果 | 0.861 | 0.864 |
| 完整首次验证 | 695.295 | 1446.038 |
| 重跑同一 EXE 的完整验证 | 6.907 | 6.851 |

进入 main 前的时间占验证用时的中位数分别为 99.83% 和 99.89%。追踪只能定位到创建进程与进入应用之前，无法区分系统加载、信任检查或其他系统组件。没有改变机器安全设置。

## 复测

[干净构建](../README.md#ftlc-开发构建)自动准备私有工具链。SDK 内的宿主已嵌入编译器。手动开发构建时，将 [FTLC 0.4.27](https://github.com/rysana-os/ftlc/releases/tag/0.4.27) Windows x64 编译器放在 `target/ftlc/toolchain/ftlc.exe`，把对应 LF 源码树放在 `target/ftlc/toolchain/upstream`，或设置 FTLC 和 FTLC_SOURCE。源码提交为 `7e7f8b3c66b0788b1460b643a3eeab1c93bbea28`。使用 Git 和 Python 3.10+，可选的 `--python` 需要 3.12+ 和仓库内 SDK。构建脚本只修改临时副本，镜像按内容缓存。测冷构建请指定新的 `--out-dir`。
```powershell
python -B cpp/resident/build.py
python -B cpp/tests/resident.py --python
python -B cpp/bench/ftlc_iteration.py resident --runs 1000
python -B cpp/bench/ftlc_iteration.py diagnostic --runs 1000
python -B cpp/bench/ftlc_iteration.py fresh --runs 21
python -B cpp/bench/ftlc_startup.py --runs 21
```
