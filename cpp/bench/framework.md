# C++ 本机框架回归和 FTLC 实测

[English](framework.en.md) · [逐条回归索引](guarantees.md) · [使用说明](../README.md)

> 本文保留当时的基线。使用这些结果前请核对[当前范围与验收方法](../../docs/design-cpp-transition-2026-12-31.md)。

本次比较使用 Windows 11 x64、FTLC 0.4.27、Python 3.14.10。基线是本轮开始时复制的 C++ 工作树，仓库 HEAD 为 `24855b06`，其中 C++ 工作树尚未提交。Rust 0.25.2 的承诺登记表提供行为对照，本轮未重跑 Rust。四个业务应用不参与。

## 编译

两边均用 `-std=c++23 -O0 -j4 --cache=off`，每项去掉首次预热，保留 9 轮。下表为中位数。内存取编译器单次峰值的中位数。单函数样例在临时副本修改 `Core::Impl::call` 的错误文字，生成完整宿主并运行它校验变更。

| 指标 | 改动前 | 改动后 |
| --- | ---: | ---: |
| 全量编译和链接 | 135.08 ms | 171.97 ms |
| 单函数改动后编译和链接 | 136.08 ms | 176.61 ms |
| 全量编译 CPU 时间 | 203.13 ms | 250.00 ms |
| 全量编译峰值工作集 | 131.72 MiB | 158.37 MiB |
| 全量编译峰值提交内存 | 303.27 MiB | 336.78 MiB |
| 宿主可执行文件 | 908,288 B | 1,182,720 B |
| 单改动重建并启动校验 | 630.02 ms | 727.00 ms |

改动后两种编译的 p95 分别为 194.67 和 182.61 ms。9 轮单改动编译均在 200 ms 和 500 MiB 以内。新进程启动波动较大。重建并校验的 p95 为 2034.68 ms。9 个样本的 p95 就是最大值。

## 在真实宿主里修改函数

单独对 `Host::status` 做 9 次不同的源码修改，每次验证返回值。在常驻宿主内，每次只生成和切换一个函数。此处记录的是[增量前端](project.md)引入前的版本，当时每轮仍处理整个项目。477 个函数中有 463 个绑定到原生入口。首次建立开发宿主用时 2182.17 ms。独立测试另验证两个函数同时切换时 Python 插件的 PID、代次和计数器保持不变，遇到未绑定函数时整批拒绝。

| 指标 | 重建并启动 | 常驻宿主 |
| --- | ---: | ---: |
| 保存至验证完成，中位数 | 839.49 ms | 385.06 ms |
| 保存至验证完成，p95 | 1398.54 ms | 604.03 ms |
| 编译阶段中位数 | 187.08 ms | 350.09 ms |
| 验证阶段中位数，含新进程启动 | 604.07 ms | 12.39 ms |
| CPU 时间中位数 | 265.63 ms | 359.38 ms |
| 峰值工作集中位数 | 158.99 MiB | 235.09 MiB |
| 峰值提交内存中位数 | 336.78 MiB | 305.61 MiB |

常驻宿主末轮工作集为 110.59 MiB，私有内存 177.48 MiB。新进程路径的内存取编译与执行两个进程峰值的较大值，常驻路径取进程自启动以来的峰值。各列分别统计中位数，阶段中位数不一定相加等于总耗时。

## 运行时

相同驱动程序隔轮交换运行次序，共 5 组。原生指标每组取 11 次预热后样本的中位数，服务调用按批次均摊。Python 场景使用仓库 SDK，验证配置变化、校验隔离、换版、失败保旧和无关实例代次。使用 psutil 每约 10 ms 采样，短峰值可能漏采，进程树工作集可能重复计算共享页。

| 指标，中位数 | 改动前 | 改动后 |
| --- | ---: | ---: |
| 800 行逆序依赖启动 | 2.546 ms | 2.611 ms |
| 800 行中替换末端插件 | 0.508 ms | 0.528 ms |
| 原生服务调用 | 135 ns | 138 ns |
| Python 场景冷启动 | 220.94 ms | 239.49 ms |
| 跨进程服务调用 | 0.872 ms | 0.948 ms |
| 仅改配置 | 8.94 ms | 7.00 ms |
| Python 源码换版 | 212.94 ms | 217.48 ms |
| 候选失败并回滚 | 236.02 ms | 222.44 ms |
| 宿主驱动峰值工作集 | 6.38 MiB | 6.55 MiB |
| 含候选和 SDK 的进程树峰值工作集 | 88.91 MiB | 91.71 MiB |
| 运行时整个场景的进程树 CPU 时间 | 0.797 s | 0.875 s |

另做了 20 次源码换版和 100 次配置更新，每次检查结果。各轮结束时均有两个 Python 子进程，宿主工作集从 6.54 到 6.55 MiB。进程树从 61.92 到 62.15 MiB，含校验和临时候选的采样峰值为 92.66 MiB。短测结果不能排除长期泄漏。

## 复现

常驻编译器依赖项目版 FTLC 的源码与工具。首次准备参见[项目编译说明](project.md)。最后一条需要 psutil 和保留的基线副本，换机器时将参数指向旧版 C++ 源码树。命令在仓库根目录运行。

```powershell
python -B cpp/build_ftlc.py --test
python -B cpp/build_ftlc.py --release --out-dir target/ftlc/release --test
python -B cpp/project/build.py --host-only
python -B cpp/tests/project.py --python
python -B cpp/bench/ftlc_build.py --runs 9 --out target/ftlc/measurements/build.json
python -B cpp/bench/ftlc_project.py --runs 9 --out target/ftlc/measurements/iterations.json
python -B cpp/bench/framework.py --before target/ftlc/framework-p01-b220fd5/before --runs 5 --soak --out target/ftlc/measurements/framework.json
```
