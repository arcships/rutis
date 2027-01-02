# Rutis 跨运行时原生 GC 实验

[English](embedded-nativegc.en.md) · [宿主使用说明](../embedded.md) · [引擎改动](../archive/original/embedded/native/inject.py)

> 本文记录历史实验。复跑原命令请先[恢复快照](../archive/README.md)。现行维护范围见[切换说明](../../docs/design-cpp-transition-2026-12-31.md)。

在 Windows x64 的 Rutis C++ 宿主中，定制的 CPython 3.14.10 和微软 libnode 26.15.0 可以协作判断跨堆环。沿用普通 `rutis.call`、身份保持和写回规则。无需用户登记引用、启动调试器或暴露调试端口。

## 实际改动

* [Node-API](../archive/original/embedded/native/rutis-node.inc) 给本次试探的宿主句柄加临时标签，保留强引用，并临时保护受观察的外部句柄。[V8](../archive/original/embedded/native/rutis-remark.inc) 在一次主 GC 中暂缓扫描这些标签，记录普通根和弱映射传播后的可达性，在清理弱引用前恢复全部根并完成标记。试探期间不执行宿主回调。Node 使用 `--without-inspector`，测试断言 `process.features.inspector` 为假。上游 V8 构建仍生成内部协议代码。Rutis 不使用 inspector、堆快照、闭包枚举或属性猜测。
* [CPython](../archive/original/embedded/native/rutis-python.inc) 在子解释器锁内通过 `tp_traverse`、试探计数和原生环检测检查容器。只减去对应宿主的一份试探引用。恢复原代链和标志，不修改真实引用计数。胶囊的每一份引用都要在不可达容器中得到解释。冻结、预算不足或未知持有者会延迟回收。
* [宿主](../embedded/views.cpp) 默认每个所有者选择 512 个原生根。页外对象和在途消息保活。发现额外的 C++ 持有者时，下一轮将相应对象视作外部根，重新传播。跨轮只保留提升的 ID。提交时再次检查每个所有者的版本和句柄计数。退役实例优先尝试与直接邻居一起回收，无进展再检查完整强连通分量。各线程在接收下一次调用前分别释放原生句柄和清理弱引用。
* 增量单位是跨堆页和传播轮次。V8 先结束已有增量标记，再做一次同步主堆采样。CPython 在锁内完成当前页，最多遍历 65,536 个对象和 262,144 次访问。V8 每次接收至多 131,072 个根与观察句柄。预算涉及安全和活性取舍，大图可能长期保留。没有每次停顿的硬上界。

## 安全回归

[旧版复现和新版用例](../archive/original/tests/embedded_hidden.py) 把 JS → Python → JS 环留在独立模块的私有字段里，旧版等 700 ms 后访问报 `Error: collected graph target`。新版在该拓扑和三个 JS 环境中，分别通过私有字段、WeakMap、闭包、Promise 和[原生扩展的 napi_ref](../archive/original/tests/embedded_pin.cpp) 保留对象。每组建立 32 个环，在保留的环上读写两次，再释放至零。WeakMap 测试丢弃键，表仍存活。

[CPython 独立回归](../archive/original/tests/embedded_python_gc.cpp) 重复 1,000 轮，交替增加和删除 functools.partial 持有的根，检查冻结、超限、析构器、弱引用和后续原生回收。其他测试覆盖 C++ 在宿主关闭后持有跨三堆对象、失败重载保留旧服务、溢出、并发写入和旧代继续读写。只支持受信任且正确遵循各引擎引用协议的扩展。未验证绕过句柄或引用计数的裸指针、任意后台线程和所有复活行为。

## 停顿与资源

Windows x64，同机，两个宿主使用相同服务脚本和固定依赖目录。真实包包括 humanize 4.12.1、semver 7.7.2，缓冲区回归还使用 crc32c 2.9.post0、@node-rs/crc32 1.10.6。Pillow 12.1.1 用来验证子解释器拒绝不兼容扩展的预期错误。旧宿主使用预编译引擎。新引擎使用 clang-cl 的 /O1、small-icu、关闭 Temporal 和 OpenSSL 汇编的实验配置。构建配置和机器负载也会影响差异。

六种 3 到 5 堆拓扑各 96 个环。下表为毫秒。共同阶段计时包含等待各线程就位和提交，各引擎回调各自测量本地 GC。清理可能与其他线程并行，各列不可相加。

| 指标 | 旧版 | 原生版 |
|---|---:|---:|
| 共同阶段 p95 / 最大 | 1.810 / 1.893 | 0.615 / 1.552 |
| V8 GC p95 / 最大 | 9.384 / 31.407 | 3.516 / 4.657 |
| CPython GC p95 / 最大 | 5.182 / 8.165 | 2.253 / 4.862 |
| V8 GC 次数 / 总时长 | 158 / 621.37 | 271 / 445.42 |
| 共同阶段次数 / 总时长 | 29 / 14.12 | 89 / 24.74 |
| 建环总耗时 / 宿主 CPU 总增量 | 489.29 / 3000 | 376.25 / 2625 |
| 释放最后根至观察到归零的中位数 | 324.08 | 407.44 |
| 最高进程工作集 MiB | 98.81 | 96.23 |

每种拓扑另测 256 个环，另启 9 个进程各建 64 个环，均按预期归零。归零用 100 ms 或更长间隔轮询，包含调度和重试时间。原生版 96 环测试的本地释放阶段 p95 为 6.266 ms。单次停顿下降，但共同阶段次数增多，最终回收也可能更晚。

| 原生版负载 | 共同阶段 p95 | V8 GC p95 | CPython GC p95 | 本地释放 p95 |
|---|---:|---:|---:|---:|
| 每拓扑 256 个环 | 1.475 | 3.716 | 2.505 | 6.051 |
| 并发写入 | 0.229 | 4.720 | 3.226 | — |
| 连续热更新 | 0.582 | 4.650 | 3.047 | 8.374 |
| 双向各 10,000 个环 | 4.293 | 10.949 | 10.704 | 22.507 |

* Python 和 JS 发起的 10,000 环分别用 8.47 和 8.10 秒建立。宿主 CPU 增量 5.28 和 4.77 秒。建完后约 1.60 和 1.65 秒观察到只剩两个根，再分别释放至 1 和 0。最高采样工作集 98.65 和 103.82 MiB，结束时 67.89 和 66.98 MiB，起始 61.09 和 62.10 MiB。共同阶段最大 5.146 ms，V8 和 CPython 单次最大 13.768 和 23.461 ms，本地释放最大 26.777 ms。
* 两种所有者合计 320,000 次原子加，16 组双写均有重叠，最少 193 ms。两次成功重载与写入分别重叠 164 和 255 ms，峰值工作集 97.54 和 104.04 MiB。
* Python 和 JS 各 50 次单服务热更新，耗时中位数 107.09 和 139.92 ms，p95 为 128.15 和 167.77 ms。峰值工作集 87.66 和 77.45 MiB。两边起始和结束均为 15 线程。结束工作集仍比开始高 11.81 和 4.70 MiB。

## 普通调用

三个进程启动轮次交替新旧顺序，共 19,200 次进程内计时。包含包逻辑，排除输入构造和标准输入输出。表内是每次调用 p50 / p95，单位微秒。普通调用的变化有快有慢。

| 方向 · 小对象或数组长度 | 旧版 | 原生版 |
|---|---:|---:|
| Python → JS · 小对象 | 46.10 / 114.40 | 42.60 / 122.50 |
| Python → JS · 256 | 101.60 / 208.80 | 86.70 / 222.80 |
| Python → JS · 1024 | 205.70 / 432.60 | 261.85 / 496.50 |
| JS → Python · 小对象 | 53.00 / 166.10 | 68.55 / 196.10 |
| JS → Python · 256 | 70.50 / 175.30 | 89.30 / 235.80 |
| JS → Python · 1024 | 135.30 / 274.10 | 114.00 / 272.00 |

## 复现

在仓库根目录使用 PowerShell 7。[构建入口](../archive/original/embedded/native/build.ps1) 校验源码哈希，在工作目录注入补丁。需要 VS 2022 C++ Build Tools 和 Windows SDK、Python 3.14.10 x64、Node 24+、npm、CMake、Ninja、MSYS2 UCRT64、curl 和 tar。首次构建会编译 V8。低内存机器可先单独运行构建入口并设置 `-Jobs 3`。

```powershell
./cpp/embedded/verify.ps1
$work = "target/embedded-runtime"
$exe = "$work/build/cpp/embedded/rutis-embedded-host.exe"
$env:PATH = "C:/msys64/ucrt64/bin;" + $env:PATH
python -B cpp/bench/embedded_gc.py $exe "$work/packages" "$work/gc-run"
python -B cpp/bench/embedded_adaptive.py $exe "$work/packages" "$work/calls.json" --focus --long-dense --only-auto --launches 3
```

本机用已有引擎在另一空目录重建宿主。复用依赖时，指向其他目录的 Windows 联接会触发示例的包边界检查，报 `Error: dependency outside package root: semver`。将依赖复制到示例使用的实际目录后，示例返回 `7,500`，两种语言报告相同 PID。

基准目录必须是新路径。`--timed-before` 可传入保留的旧版计时宿主。`RUTIS_GC_LOG` 输出每线程事件。测试中使用定制 python314.lib 作为唯一 Python 导入库，避免混用两个同名 DLL 导入表。部署时不得只替换其中一个引擎。
