# Rutis 的 FTLC 构建实测

[English](ftlc.en.md) · [构建指南](../README.md)

> 本文保留当时的基线。使用这些结果前请核对[当前范围与验收方法](../../docs/design-cpp-transition-2026-12-31.md)。

Windows 11 x64，Intel Core Ultra X7 358H，FTLC 0.4.27 Windows 实验版。每次启动新的编译器进程，使用 `-std=c++23 -j4 --cache=off`，从全部宿主源码生成可执行文件。一次预热后保留 21 轮，每轮依次执行全量和单函数修改。全量与修改列为中位数 / P95，CPU 列为中位数，内存取两种任务共 42 个样本中的最高值。

| 宿主构建 | 全量 ms | 修改一个函数 ms | 编辑后 CPU ms | 最高工作集 MiB | 最高提交 MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| 旧值类型 `-O0` | 314.75 / 322.03 | 313.24 / 326.18 | 406.25 | 234.12 | 414.73 |
| Value `-O0` | 143.94 / 147.71 | 143.88 / 149.02 | 187.50 | 132.66 | 303.29 |
| Value `-O3` | 323.16 / 334.18 | 324.53 / 332.54 | 812.50 | 202.72 | 367.70 |

开发版全量 21/21 低于 2 秒，修改后 21/21 低于 200 ms，工作集与提交峰值都低于 500 MiB。首轮预热分别为 144.15 ms 和 143.92 ms。发布版单函数修改 0/21 低于 200 ms。旧值类型对照保留了相同的 Windows 进程和路径适配，使用 nlohmann/json 3.12.0。原始旧版直接用 FTLC 编译会在启动 Python 插件时报告 `rutis-host: fork failed`。

## 时间边界

- [驱动](ftlc_build.py)将源码复制到临时目录，全量构建前删除该目录里的上次输出。随后只修改 `Core::Impl::call` 中的一条错误消息，给每次修改一个不同的编号。两次都编译链接整个程序。没有使用函数级编译缓存或运行中代码替换。
- 编译时间从启动 FTLC 前到编译器退出，含生成 PE 文件。源码复制、写入、测试和启动程序单独计算。Windows 进程计数器给出峰值工作集、峰值提交量和 CPU 时间。16 线程预试验的提交量约 689 MiB，4 线程将其降至约 303 MiB。脚本默认使用 4 线程。
- 每次生成的宿主都运行 `invoke absent.get []`，使用空配置，核对返回码和错误消息。修改后的开发版从编译到验证完成合计中位数 987.81 ms，P95 为 1981.12 ms。[后续分段追踪](resident.md)将主要等待定位在新 EXE 首次进入 main 之前。这里没有加载 Python 插件。
- 单独在已经打开的 PowerShell 中测试 [快速构建入口](../build_ftlc.ps1)，每次修改同一函数后测量整条脚本命令，输出哈希均不同。首次 247.34 ms，随后 21 次中位数 138.84 ms、P95 为 146.41 ms、最大 167.80 ms。Python 构建脚本单独调用 7 次的中位数约 216 ms，含 Python 启动。这几批数据独立采集。

## 复现

在仓库根目录运行。测试套件覆盖值类型、105 个配置用例、原生实例、事务回滚、Python、Node 和 Go。外部 SDK 的准备方式见构建指南。基准驱动只使用 Python 标准库，测量需要 Windows。

```powershell
.\cpp\build_ftlc.ps1
python -B cpp/build_ftlc.py --test
python -B cpp/build_ftlc.py --test --release --out-dir target/ftlc/release
python -B cpp/bench/ftlc_build.py --out target/ftlc/measurements/dev.json
python -B cpp/bench/ftlc_build.py --release --out target/ftlc/measurements/release.json
```

解压测量包中的 `comparison` 到同一目录后，可以复现旧值类型对照。

```powershell
python -B cpp/bench/ftlc_build.py --source comparison/before --extra-include comparison/include --out target/ftlc/measurements/previous-ftlc.json
```

结果文件包含源文件摘要、编译器版本和摘要、首轮、每轮原始数据以及汇总。检查源代码时，`core.hpp` 的依赖从 15 个编译单元中的 15 个降至 17 个中的 9 个。此数字来自额外的 GCC/Ninja 依赖记录。
