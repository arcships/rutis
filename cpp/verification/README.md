# C++ 模块的内存安全验证

## 开发者看到什么

**插件作者**使用 `ftlc-native` 时，返回局部变量地址、悬空视图、移动后使用、隐式复制会重复释放的资源和遍历中修改容器这五类 FTLC 诊断会导致 `compile-error`。检测到的错误会拒绝本轮更新，旧模块继续服务。检查依赖 FTLC 的诊断覆盖范围。只加载可信原生代码。

在每个后端，`Module::Value` 只在当前回调中有效。保存状态时用 `ctx.save(value)`，下次用 `ctx.state()` 取得新句柄。跨调用复用旧句柄、负数和未分配的槽位都会报告 `invalid or stale module value`。插件收到的裸指针依然是借用。不要保存字符串地址、回调或宿主指针。

**宿主维护者**使用 Lean 4.19.0、Java 和 TLC 1.7.4，在仓库根目录运行以下命令。CI 锁定了工具的摘要。

```sh
python -B cpp/verification/check.py /path/to/tla2tools.jar
c++ -std=c++20 cpp/verification/handles.cpp -o handles
./handles
```

成功时包含以下输出。

```text
PASS Lean Handles.lean -> module_handles.hpp
PASS Lean Contracts.lean -> contracts.hpp
10380 states generated, 2360 distinct states found, 0 states left on queue.
9639 states generated, 2889 distinct states found, 0 states left on queue.
PASS native handle arithmetic
PASS native contract predicates
```

生成结果不同会报 `module_handles.hpp differs from Handles.lean`。修改算术后用 `lean --run cpp/verification/Handles.lean > cpp/src/module_handles.hpp` 重新生成 UTF-8 头文件，审阅差异并重跑测试。

## 证明和假设

- [Lean](Handles.lean) 用同一组表达式做自然数运算和生成 C++。证明覆盖 63 位正值范围、编解码往返、页间互斥、外来页被排除和当前页的位置计算。检查脚本比对生成文件。渲染器、C++ 编译器和原子操作是受信部分。
- [宿主](../src/module.cpp) 通过原子递增为每次调用分配独立的页，每页 256 个值。每个已加载的宿主映像使用独立的号码空间，耗尽时拒绝分配。页号未持久化。句柄不能跨进程、跨宿主映像传递，也不能用于鉴权。
- [TLA+](ModuleReload.tla) 在 4 个映像和 3 个并发调用者的范围内检查候选版本隔离、拒绝更新、发布和旧映像保活。它描述事务约束。实际代码用共享所有权保活，另有真机上的模块回归和 Linux 宿主 ASan、UBSan 测试。动态生成的机器码没有经过宿主的 sanitizer 插桩。

## 编译检查与对象图迁移

**插件作者**在 `ftlc-native` 使用普通 C++。FTLC 在类型化 AST 上沿直接调用追踪实参、返回借用、字段偏移和 `Module::Value` 类型。以下代码能通过检查。

```cpp
using V = rutis::Module::Value;
struct PairZ { V a,b; };
V take(PairZ& p) { return std::move(p.a); }
void use(PairZ& p,rutis::Module& ctx) {
    take(p);
    ctx.reply(p.b);
}
```

把最后一行改成 `ctx.reply(p.a);`，编译器报 `rutis: use of moved field in 'p' at byte 0`。重新赋值后可读。返回指向局部存储的借用会报 `rutis: borrowed result escapes local storage in 'x'`（函数名为 `x`）。把字符串传给 `ctx.number` 会报 `rutis: incompatible value kind for Module::number`。通过输出参数、字段或聚合返回值把短生命周期地址写给外层时会报 `rutis: borrowed storage would outlive its owner`。外层宿主可能只显示 `compile-error`。动态类型在调用时验证，错误示例为 `expected integer`。新版拒绝后旧实例继续服务。

在 `ctx.defining()` 分支声明快照结构。下面的第二版把旧字段 `count` 改为 `score`，添加默认值为 9 的 `bonus`。数值、布尔值和空引用默认值用 JSON 字面量，字符串默认值直接传文本。引用允许空值。

```cpp
ctx.version(2);
ctx.graph_field("Node","score","integer",nullptr,"count");
ctx.graph_field("Node","bonus","integer","9");
ctx.graph_field("Node","next","ref:Node");
```

首次启动用 `ctx.graph("a")` 建根，`ctx.link("b")` 表示指向 b 的引用。用 `ctx.set_node(g,"a","Node",fields)` 录入或替换节点，用 `ctx.save(g)` 提交。读取用 `ctx.node(g,"a")` 或 `ctx.follow(g,ref)`，返回的是字段副本。重载时宿主先在临时表按 ID 完成迁移，再启动候选实例并校验提交。缺少目标时报 `dangling or mistyped graph reference: a.next`，无映射的旧字段会报 `unmapped graph field: a`。[`GRAPH` 完整示例](../tests/checked_modules.py)包含环、共享边和失败回退。`$rutis_graph`、`root`、`nodes` 组合保留给图快照。普通快照继续走已有路径。

**发行维护者**在 `source-modules` 中可见以下输出。

```text
PASS incremental = clean native image, (reused, generated) (0, 8) (1, 7) (0, 8)
PASS field ownership, alias, branch, loop, borrow escape and SDK typing
PASS cyclic graph, alias, defaults, rename, failed save and rollback
```

第一行的数量随目标和源码变化。pip、npm、归档安装测试均要求捆绑编译器能运行正确模块、拒绝错误实参。终端用户无须安装 Lean、Java 或系统 C++ 工具链。

## 验证边界

- [Contracts.lean](Contracts.lean) 证明半开区间冲突、偏移链、分支合并、重新赋值、借用逃逸判定、已知和延迟类型检查。生成的 [C++ 判定函数](../src/contracts.hpp) 用于 [FTLC](../ftlc/ownership.inc) 与 [宿主](../src/module.cpp)。分支合并保留可能已移动的范围。按调用栈深度检查输出参数与聚合载荷，证明多级存储的传递性和最大深度合并规则。循环检查两轮。块内提前结束的生命周期、间接写入和较复杂的别名链仍可能漏检或误报。递归引用、调用层数超过 64 或单个入口超过百万次表达式访问会被拒绝。间接调用、特殊别名、指针算术、并发数据竞争和完整 C++ 语义没有证明。
- [增量后端](../ftlc/incremental.inc) 每次重做模块前端检查和链接。仅复用完整键一致、无重定位的单块整数叶函数。每个宿主至多缓存 8 个模块，每个最多 1 MiB。缓存存在内存中，经私有目录交给随包编译器。证明假设缓存条目来自同一确定性后端、键完整且内容可信，给出逐函数和整批选择与干净生成等价。真实机器码另做字节对照。
- [迁移](../src/module_graph.inc) 的 Lean 模型证明载荷转换成功时保留 ID 和边，转换失败时保留原图。字段按旧身份对应。TLC 穷举 3 个节点各 1 条出边的全部图及分步迁移和读取交错。实际迁移支持多条边。原生对象地址、任意指针、文件句柄、插件自行写入的新图均在拓扑证明之外。
- 受信部分包括 FTLC 的解析、降级、实参映射和机器码生成，C++ 的控制流遍历、缓存键构造、图序列化与提交，以及 Lean 表达式到 C++ 的打印器。CI 比对生成头、执行原生判定穷举和行为测试。重新生成用 `lean --run cpp/verification/Contracts.lean > cpp/src/contracts.hpp`。不一致会报 `contracts.hpp differs from Contracts.lean`。

## C++ 发行协议验收

**宿主维护者**使用 Java 21 和 TLC 1.7.4 运行 [Rust 原有的九组协议模型](../../specs)。发行工作流锁定 jar 摘要，执行全部配置，包括变异配置。修改任一组的 `expected.txt` 时同步维护[逐项实现对照表](bindings.tsv)。在仓库根目录准备完整 CMake 构建和 Lean 4.19.0 后运行以下命令。

```sh
python -B cpp/verification/protocols.py /path/to/tla2tools.jar target/tla
python -B cpp/verification/check.py /path/to/tla2tools.jar --report target/tla/native.json
python -B cpp/acceptance.py target/cpp --tier full --all --out target/cpp-evidence
```

TLC 和原生检查的输出示例如下。反例的状态数可能随搜索顺序变化。

```text
PASS call-lifecycle/call-healthy ok expected ok states=1155 exit=0
PASS call-lifecycle/call-mut-late-reply-twice violated:SettlesAtMostOnce expected violated:SettlesAtMostOnce states=229 exit=12
PASS NativeTransaction/cancel violated:Drained
PASS CallCompletion/retry violated:Once
```

**发行审查者**可以查看每个配置的运行日志、反例动作、输入摘要和 `switch-review.json` 汇总。缺少协议测试可执行文件时，`ctest_issues.protocols` 会显示 `missing protocol executable`。原有 240 项包括 109 项正常完成和 131 项预期反例，后者包含 111 项不变量违反、13 项死锁、7 项活性失败。保留故障变体作为反向验证，其中部分描述备选策略。C++ 回归检查可观察行为，例如拒绝等待环、每个请求只结算一次。不同搜索范围和变体可以共享同一条回归。对照表记录了这种关系。它不能证明 C++ 实现与模型等价，也不保证真实传输能逐动作重放每条模型轨迹。

各平台的 CTest 输出必须包含全部对应行为的通过记录。[CallCompletion](CallCompletion.tla) 检查完成回调抛异常、迟到结果、取消记录残留和引用释放。[NativeTransaction](NativeTransaction.tla) 检查两个写入方、写入尚未退出时的取消、快照准入、提交、拒绝与旧实例清理。对独立实例检查的是其动作始终可执行。发行还要求映像和对象图模型、九个 C++ 变体和 Lean 头文件检查通过。工作流在 Linux 统一运行 TLC，在 Windows x64 以及 Linux、macOS 的 x64 和 arm64 上分别验证实现。

**C++ 集成方**可以在 `Context::listen` 中设置 `ListenerOptions::prefix` 启用前缀匹配，默认精确匹配。在所有者线程上调用 `host.revoke_peer("pipe","device")` 会断开指定对端，并以关闭码 4003 拒绝此监听路由上排队中和后续的同名对端。其他对端仍可使用该路由。撤销持续到宿主关闭。路由无效或对端 ID 为空时会抛出 `expected a listening route and peer ID`。

## 用 Lean 检查协议抽象

**宿主维护者**需要前文锁定的工具和 C++20 编译器。用 `--projection path/to/rutis-projection` 指定已有的 CMake 构建，省略时会临时编译观测程序。请使用独立的输出目录。以下命令后列出了成功检查的最后几行输出。

```sh
python -B cpp/verification/check.py /path/to/tla2tools.jar --report target/proof/native.json --negative
lean -DwarningAsError=true target/proof/Certificate.lean
```

```text
PASS Lean CallCompletion 16 states 32 transitions
PASS Lean NativeTransaction 140 states 312 transitions
PASS Lean ModuleReload 2360 states 10379 transitions
PASS Lean GraphMigration 2889 states 9612 transitions
PASS Lean 16 observations
PASS Lean atomicTicket exclusiveAfterSignal allTickets inlineAck
PASS Lean rejected missing
PASS Lean rejected extra
PASS Lean rejected target
PASS Lean rejected initial
PASS Lean rejected busy
PASS Lean rejected detach
```

修改转换后，可能会出现 `Lean rejected Certificate` 和 `Iff.rfl` 类型不匹配。不支持的 C++ 判定会报告 `unsupported decision term` 和相关词元。调整模型范围前请重新审查映射，预期转换应独立于候选实现。

**发行审查者**可以下载 `tla-native`，对其中的 `Certificate.lean` 单独执行第二条命令。[TLC](check.py) 导出四张可达状态图。[C++ 观测程序](projection.cpp) 从自己的初始状态开始枚举，调用[生产代码使用的判定函数](../src/transition.hpp)，不读取 TLC 数据。[读取器](refinement.py) 将 TLC 节点标识展开成包含全部变量的有序元组，每项用一个字节表示，集合用位掩码，映射按固定键序排列。发现碰撞、记录格式错误、状态缺失或不可达时拒绝验收。双方规范化后的初始集合和边集分别进入 Lean。[证明](Refinement.lean) 通过内核归约检查两者相等，推导任意有限前缀和允许停留在原状态的无限行为一致。状态数和摘要不足以完成这项证明。发行流程会重建输入，要求五个平台的观测输出都与证明一致。失败时目标名后会显示 `differs from Lean projection`。

**插件开发者**继续使用原有接口。取消请求时，会话先从待处理表移除请求，再发取消帧。因此即使传输层在发送过程中立刻返回确认，也只会看到取消记录。CTest 的 `protocols` 输出 `PASS immediate_ack`，回归时报告 `cancel exposed a request both live and cancelled`。

### 证明范围

- 四张图分别覆盖一张请求票据、两个写入方、四个映像与三个工作者、三个各有一条出边的节点。比较不带动作标签的状态与转换，不含公平性。观测程序独立模拟发布、保活和复制等效果，没有为每条边运行一整个宿主。
- [观测映射](observations.py) 检查九组历史模型和四个原生模型中的 16 个选定条件。适配器匹配正常语义的具名 TLA+ 片段，翻译受限的 C++ 表达式，并对调用位置做词法检查。把暂停的所有者视作已标记、调用路径已按会话解码、事件声明匹配所选事件名等都是映射假设。判定证明仅覆盖这些观测，原有 240 个配置仍在 TLC 中执行。
- 开放会话的证明针对每个带代际的键在待处理表和取消表中的成员关系。适配器提取传输或回调前的部分有序修改，并读取 CallCompletion 的同时赋值。证明覆盖任意数量的键，以及正常回复、取消、迟到回复和确认组成的任意有限有效序列。假设键不复用、槽位互斥、所选路径成功执行。拒绝的输入终止投影。串联 future、分配失败、传输抛异常和数据竞争均在定理范围之外。
- 受信部分包括解析器、观测映射的选择、表和容器语义、观测点的调度、TLC 枚举、C++ 编译器及 Lean 内核。尚未证明完整 C++ 语义、编译器、系统调度、任意插件的内存安全或分布式宿主的活性。
