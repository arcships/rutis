# 在 Rutis 宿主中直接修改 C++ 函数

[English](project.en.md) · 2026-12-28 · Windows x64 实验版

Agent 可以直接通过已有的本地控制通道[编辑常驻源码](buffers.md)。下方测量数据来自先前版本的文件监控路径。

## 开发者看到什么

**宿主开发者及 Agent** 在仓库根目录运行下列命令。需要 Python 3.10+、Git、FTLC 0.4.27 及其对应源码，路径设置见[工具链说明](resident.md)。构建脚本只修改私有副本。开发宿主会执行本机代码，只在可信工作树中启用。

~~~powershell
python -B cpp/project/build.py
.\target\ftlc\project\rutis-project.exe dev cpp/examples/development --project
~~~

在 [loader.cpp](../src/loader.cpp) 的 `Host::status` 中把 `? "host" : id` 改为 `? "builtin" : id` 并保存。下一次查询 `status`，`services["rutis/loader"]` 会返回 `"builtin"`。无需登记函数或提交编辑指令。以下为实测日志，`us` 是编译线程的微秒数。

~~~text
project applied ir=1 functions=477 bound=463 calls=11369 generated=1 switched=1 callers=3 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=9067 read_us=9053 open_us=8915 us=6722 mode=body parsed=1 lowered=1 regions=1 reclaimed=0 ast_bytes=731248 shared_bytes=31836320 reason=none rutis::Host::status
~~~

`mode=body` 表示直接解析函数体，`mode=full` 表示走完整编译流程。`parsed` 统计进入 FTLC 函数体解析器的次数，`lowered` 统计生成中间表示的函数数，`ir` 统计后端访问次数，包含运行库。`generated` 和 `switched` 分别统计生成和发布的项目函数。`callers` 统计直接调用方，同一调用方只计一次。`regions` 是当前快照中拥有新版本的函数数，`reclaimed` 是已回收的旧版本数。`ast_bytes` 统计活跃版本分配区的使用量，含解析临时对象。`shared_bytes` 统计共享分配区的使用量。两项都不覆盖单独分配的初始 AST、容器堆内存、预留空间或 JIT 页。进程内存请看工作集与提交量。

`images` 是活跃 JIT 函数数，`retired` 是已替换掉的旧映像数。`literal_bytes` 与 `freed_literals` 统计可回收字面量的当前及累计释放字节数。`pins` 和 `pinned_bytes` 统计需要稳定地址的内容数和页面提交量。`jit_bytes` 包含活动函数页及固定页。`release_errors` 记录页面释放失败。`refresh_us` 从收到通知算到提交编译，包含 `read_us` 的文件读取及快照比较。`open_us` 单独统计快照内打开文件的时间。

启动前可设置 `$env:RUTIS_FTLC_INDEX='Value::size'`。也可以传入路径片段或 `*`。编译成功后，标准错误流会显示匹配的条目及其项目内直接调用目标。路径后为行号。

~~~text
cpp/src/value.cpp:104 bound rutis::Value::size
  -> rutis::Value::is_array@cpp/include/rutis/value.hpp:51
  -> rutis::Value::is_null@cpp/include/rutis/value.hpp:49
  -> rutis::Value::is_object@cpp/include/rutis/value.hpp:50
~~~

`bound` 表示入口已绑定，仍需通过链接检查。`rebuild` 表示需要重建宿主。以下两次失败分别来自无效表达式和同时改动 `supervisor.cpp` 中的两个函数，其中一个没有绑定入口。两次均保留上次成功发布的代码。

~~~text
project rejected ir=0 functions=477 bound=463 calls=11369 generated=0 switched=0 callers=0 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=590 read_us=582 open_us=530 us=182584 mode=full parsed=3146 lowered=0 regions=0 reclaimed=0 ast_bytes=0 shared_bytes=0 reason=fragment-diagnostic compile-error
project rejected ir=2944 functions=477 bound=463 calls=11369 generated=2 switched=0 callers=0 jit_bytes=65536 images=1 retired=0 literal_bytes=31 freed_literals=0 pins=10 pinned_bytes=40960 release_errors=0 refresh_us=2131 read_us=1980 open_us=1396 us=315575 mode=full parsed=3208 lowered=3455 regions=0 reclaimed=0 ast_bytes=0 shared_bytes=0 reason=outside-body rebuild-required unbound rutis::Impl::supervise
~~~

语法错误会先显示 FTLC 的文件、行列和诊断，最后一行以 `compile-error` 结束。修好后再次保存即可。函数体外的修改即使只改空格也可能收到 `rebuild-required declarations cpp/src/loader.cpp`。函数集合、静态数据、异常类型或新符号无法兼容时也会要求重建。此时停止开发宿主，重新执行上面的两条命令。重新启动未重建的宿主时，它会对照内嵌源码重新应用磁盘修改。

**插件作者及部署人员** 无需修改插件、服务协议或配置。常规构建不开启此功能。运行 `rutis-project run --project` 会输出 `rutis-host: unknown option --project`。示例配置只提供空的插件列表。可替换为实际项目目录。

## 常驻状态和失效范围

[构建脚本](../project/build.py) 和 [FTLC 源码补丁](../project/frontend.py) 用同一版本的编译器构建原生入口表和开发宿主。第一次升级要运行完整构建。项目调用点保留独立的运行库调用，便于后续重定位。普通发布构建不受影响。

- [编译线程](../project/engine.cpp) 保留首次编译的词法输入、AST、类型表、各翻译单元的名字查找环境、函数签名以及全局变量使用信息。此次编译包含 `cpp/src` 的 19 个源文件和开发接口桩。初始解析 3,208 次，生成 IR 3,455 次，后端访问 2,944 个函数。项目内有 477 个可达条目，463 个绑定到原生入口，11,369 个直接调用点。启动时设置 `$env:RUTIS_FTLC_VERIFY='1'` 可验证所有已绑定入口的重定位，本次输出 `project check linked=463 failed=0`。
- [会话](../project/session.inc) 通过差异区间查找唯一的函数体。[解析器](../project/parse_fragment.inc) 在原作用域重新分词、解析并检查这个函数，复用其声明和类型。后端用相同 ABI 生成机器码。[调用图](../project/incremental.inc) 只更新该函数的出边和对应的反向索引。调用方通过稳定入口访问新代码。纯空白改动通过指纹比较后可以生成和切换零个函数。
- [函数体内存管理](../project/lifetime.py)把表达式、语句、局部变量、临时类型和重载探测对象放入当前函数版本的分配区。类型和符号保留原有声明身份，翻译单元之间只保存和基础符号表不同的条目。解析器在副本上建立临时查找缓存。成功发布后替换该函数的版本，回收旧版本和临时 IR，截断本轮追加的词法输入。每个已编辑函数都保留最新的 AST 和字面量，完整分析时的基础快照继续常驻。
- [作用域处理](../project/fragment_scope.inc)复用内容未变的简单条件编译分支、局部类及其析构函数、默认初始化的静态对象及其初始化标志。异常分析比较普通调用、受保护代码和异常处理分支的传播信息。回归中验证了修改局部类外的逻辑不会重新定义该类，改坏析构函数则必须被拒绝。
- 快速路径要求改动落在 `cpp/src/*.cpp` 中一个已绑定的函数体内，且签名、全局使用和异常传播仍兼容。头文件、多函数、新模板实例、指令变化、局部类型定义变化、显式静态初始化等仍可能触发全量检查。语义错误用完整源码重试以获取准确行列，拒绝发布后继续运行旧代码，下一次保存重新建立编译状态。没有对象布局迁移。
- [链接器](../project/link.inc)先建立候选页并完成重定位。写入完成后将代码页改为只读可执行。宿主的唯一应用线程停在开发循环，已返回的回调只能通过稳定入口再次调用。整批更新通过检查后才切换入口，再释放对应旧页并复用低地址空间。没有代码变化的保存保留原页。失败时撤销新页和新固定的字面量，旧入口保持不变。
- [字面量分析](../project/literals.inc)从 FTLC IR 的 `StrAddr` 跟踪所有使用，包含局部变量的写入及重读。仅在所有使用都能证明不会保留地址时，才把该字面量放入可回收的函数页。证据包括传给 FTLC 固定版本的复制、追加和比较函数。返回裸指针、传入未知函数或缺少证据的字符串按完整字节内容去重，保存在独立的只读页直到进程退出。新的外借内容仍会占用内存。
- 独立的 `--project` 开发宿主只在所有者线程执行可替换的项目代码。该模式没有加载嵌入方的原生插件。常规 C++ 宿主使用异步插件工作线程，`--resident` 中的服务调用会单独保留正在使用的机器码映射。运行中的 `main`、`run` 和异步信号处理入口等受到保护，修改它们会要求重建。自行让后台原生线程执行可替换代码不在支持范围内。提交上限为 64 MiB，按切换后仍存活的代码和固定页计算。超过限制或低地址空间耗尽时需要重启。开发循环在编译时暂停。已发布的原生代码崩溃仍会使进程退出。
- [文件监控](../project/engine.cpp)使用异步 `ReadDirectoryChangesW`。收到通知后先重新提交监控请求，只读取变更文件。遇到缓冲区溢出、未知路径或目录变更时重新核对整棵树。只在文件暂时不可读或为空时短暂重试。通知本身可唤醒宿主，近期有事件时用 0.5 ms 高精度单次定时器唤醒标准输入检查。系统不支持时仍可使用普通等待，无需提高系统全局时钟频率。

## 实测与复现

Windows 11 x64，FTLC 0.4.27 实验版。[脚本](ftlc_project.py)在实际 C++ 项目的临时副本中读取、修改、写入并原子替换源码文件。文件通知唤醒宿主，编译和切换后脚本向同一进程发出真实请求并断言新返回值。计时从读取待改文件之前开始，在断言通过后结束。不预热，不插入等待，不剔除慢轮次。宿主启动、模型推理、Agent 规划和外层工具调度不计入。每组一个进程。P95、P99 按向上取整的顺序统计量计算。时间单位为毫秒，CPU 为宿主每轮平均时间。

测试使用 `mixed`，按固定顺序在四个源文件中循环编辑六个函数，每次只改一个函数。`Host::status` 修改分支常量和文本，`Core::Impl::call` 修改错误信息并保留局部析构类型，`invoke` 与 `Value::size` 交替修改调用方和被调用方。最后两轮检查 `request` 的异常分支和 `Value::items` 的静态对象与异常返回。测试脚本会在首轮 `invoke` 中增加实际调用以触发最后一项。

上版保留了上次原始 1,000 轮数据。第一轮长测在系统临时目录 C 盘完成。第二轮改用定长缓冲区顺序读取文件，首次目录核对移到就绪通知之前，在项目所在的 D 盘重跑。两组长测都包含从第一次保存开始的连续 10,000 轮，使用相同的编辑和校验逻辑。磁盘路径与实现同时变化，不能把全部差异归因于其中一项。

| 混合修改 | <50 ms | 中位数 | P95 | P99 | 最慢 | 平均 CPU 时间 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 上版 | 983/1000 | 46.03 | 47.39 | 50.80 | 61.04 | 6.38 |
| A 组，系统临时目录 | 9985/10000 | 13.69 | 19.00 | 21.93 | 114.34 | 6.29 |
| B 组，项目所在盘 | 10000/10000 | 13.03 | 17.25 | 19.18 | 39.22 | 5.83 |

| 宿主 (MiB) | 初始工作集 | 第 1,000 轮 | 最终工作集 | 含启动的峰值工作集 | 最终私有提交 | 最终 JIT (KiB) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 上版 | 172.51 | 185.56 | 185.56 | 235.54 | 244.64 | 10004 |
| A 组，系统临时目录 | 172.34 | 175.61 | 175.57 | 235.61 | 234.94 | 112 |
| B 组，项目所在盘 | 172.32 | 175.70 | 175.67 | 235.65 | 234.94 | 112 |

| B 组各函数 | <50 ms | 中位数 | P99 | 最慢 |
| --- | ---: | ---: | ---: | ---: |
| `call` | 1667/1667 | 13.72 | 16.81 | 31.36 |
| `invoke` | 1667/1667 | 12.90 | 15.91 | 28.03 |
| `items` | 1666/1666 | 12.41 | 15.21 | 18.50 |
| `request` | 1666/1666 | 14.78 | 17.59 | 39.22 |
| `size` | 1667/1667 | 12.16 | 14.91 | 24.11 |
| `status` | 1667/1667 | 12.17 | 20.11 | 28.37 |

- 两组长测共 20,000 轮全部通过在线校验，每轮只解析、降低到 IR、生成和切换一个函数。没有全量回退、定期压缩或页面释放失败。B 组最慢的是第 551 轮 `request`，读取与比较 21.65 ms，编译线程用时 13.71 ms。
- A 组有 15 轮达到或超过 50 ms，其中 10 轮在文件读取、编译、响应校验三项中以读取最慢。第 4,590 轮为 114.34 ms，读取与比较耗时 79.32 ms。第 4,589 和 4,591 轮仅编译就分别达到 81.17 和 50.27 ms。不能保证任意机器或任意保存都低于 50 ms。
- B 组修改文件到收到发布通知的中位数为 11.85 ms，验证响应另需 1.33 ms。文件编辑、打开源码、读取和比对源码（含打开）、编译线程用时的中位数分别为 0.84、7.00、7.18、3.92 ms。上版编译线程中位数 3.59 ms，验证 17.38 ms。各阶段独立取中位数，文件通知与编辑写入可能重叠。B 组启动用时 546 ms。
- 从第 6 轮到第 10,000 轮，两组的 JIT 均固定在 112 KiB，包含 60 KiB 的六个函数映像与 52 KiB 的 13 个固定字面量页。每组分别回收 9,994 个旧 AST 版本和同样多的机器码映像，随映像共释放 415,315 字节的本地字面量。第 10,000 轮剩 252 字节本地字面量。共享分配区每轮为 31,829,728 字节。B 组从第 1,000 轮起，工作集在 175.656–175.703 MiB 内，私有提交在 234.938–235.191 MiB 内。反复编辑同一组函数时未观察到随次数增长的趋势。

- [回归测试](../tests/project.py)覆盖 136 次连续保存的分配区大小、跨文件调用边增删、语义错误恢复、条件编译、局部类型、静态对象、行号偏移和重启重放。热更新时 Python 插件的进程和代次保持不变，计数器依次返回 1、2、3。新增回归覆盖返回 `const char*` 后多次替换机器码、回读固定页内容、拒绝改动信号处理函数和批量修改失败后的回滚。

~~~powershell
python -B cpp/project/build.py
python -B cpp/tests/project.py --python
python -B cpp/bench/ftlc_project.py --project-only --phases --workload mixed --no-warmup --runs 10000 --require-reclaim --work-dir target/ftlc/project --out target/ftlc/project/workspace.json
~~~

`--require-reclaim` 包含 `--require-body` 的检查。每一轮都要通过返回值断言，并且只解析、生成 IR、编译、切换一个函数。脚本还检查版本数量、页面释放失败、回收计数、固定页数和 JIT 空间上界。`slow_50ms` 列出耗时大于等于 50 ms 的轮次。去掉 `--work-dir` 可以用系统临时目录复测当前代码。要强制全量检查可改用 `--force-full`。
