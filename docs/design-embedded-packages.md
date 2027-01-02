# C++ 宿主内的 CPython 和 Node.js 包

[English](design-embedded-packages.en.md)

> 本文记录历史实验。复跑原命令请先[恢复快照](../cpp/archive/README.md)。现行维护范围见[切换说明](design-cpp-transition-2026-12-31.md)。

## 决策

用 CMake 选项构建单独的 rutis-embedded-host。它复用同一套 Core、配置、服务查找、调用环检查和重载事务。保留 py 和 node 的协议 5 子进程路径。仅对受信任的包使用进程内路径。默认每个实例每代使用独立的 CPython 3.14 子解释器或完整 libnode 环境，各有自己的执行线程和模块缓存。用 pip --target 和 npm install --prefix 将依赖安装到独立目录。正式部署的依赖目录保持只读，切换版本用新的目录。

Core 负责准入和完成通知，把包服务的执行任务直接提交给 Service 指定的执行器。生命周期仍使用原调度。显式共享时由 RuntimePlan::instantiate_grouped 在同一次准备中复用执行器，按语言、规范化依赖目录和组名区分。共享组串行执行，组内服务不得回调其他服务，否则可能出现以插件为单位的等待环检查无法识别的死锁。部分重载只替换本次选择的服务，旧实例的模块缓存保留。需要恢复共享时同时刷新整组。额外实例和单独重启使用新环境。

## 与原多语言方案的区别

语言入口 pypkg 和 jspkg 在同一进程内使用 RuntimePlan::instantiate，因而不启动外部语言 SDK、不进行会话握手，也不支持作为远程运行时监听。自定义调用经过注入的 rutis.call 和已有 Context。按公开函数枚举方法。位置参数和返回值通过 CPython C API、Node-API 与 rutis::Value 直接转换。嵌入式服务遵循[写回规则与多运行时回收](../cpp/bench/embedded-stable.md)。普通可变容器始终保留原生所有者，所属线程逐条执行操作。Windows x64 的[原生回收实验](../cpp/bench/embedded-nativegc.md)使用定制 CPython 和 Node/V8。V8 标记普通根、闭包、私有字段和原生引用。CPython 在解释器锁保护下沿类型的遍历接口检查引用。宿主在空闲轮次之间传播可达性，断边前复核句柄数量和所属线程的版本。C++ 持有的值与在途请求会保留目标。[分片标记](../cpp/bench/embedded-slices.md)由各运行时在空闲时推进。V8 使用原生增量标记与写屏障，CPython 通过独立计数表和容器游标在切片之间释放解释器锁。切片预算耗尽后保留进度。插件执行、释放引用或热更新使旧结果失效。不能确定存活状态时保留对象。[大图回收](../cpp/bench/embedded-drain.md)分批处理大数组预标记、已证实存活的弱槽、可拆分的 Python 引用、回调和空闲页。[密集弱引用实验](../cpp/bench/embedded-weak.md)在提交前增量复查根并预备下一轮标记。[V8 弱目标清理](../cpp/bench/embedded-epoch.md)在预备标记期间分批暂存并清空候选弱槽，随后分批复查。进入 JS 或遇到另一轮 GC 时恢复待确认的槽。最终安全点确认新增标记后才能移动对象，页释放和注册记录清理在后续调度轮次进行。未处理的记录仍能取消注册。[V8 闭包与搬迁实验](../cpp/bench/embedded-closure.md)在安全点前分批处理弱映射依赖，按主回收轮次限制普通老年代搬迁候选页，分段提交整数 Set 的后备存储。最终根复查、当轮指针修复与通用分配仍然同步。插件接口不变，调用超时与 GC 停顿分开统计。[V8 增量回收实验](../cpp/bench/embedded-yield.md)让年轻代并发标记分段让出工作线程，预先构建符合条件的整数 Set 新表，并在最终安全点按标记位区间核对弱目标。排队的调用会等到弱槽全部恢复，重新标记可在后续空闲时继续。分配、最终闭包和重入仍可产生同步等待。Python 对有界闭合子图再次核对外部引用后才拆环。跨页 Python 本地环可能等到下一次完整收集，用户析构函数可以阻塞所属线程。C++ 容器可以移动转交，Python 导出可写 bytearray，Node 保留固定的 V8 BackingStore。原执行线程负责最后释放。热更新后仍有视图时，旧解释器仍可处理已发布对象的字段操作和回收，不能再接收服务调用。配置和外部协议沿用原有编码。原生扩展、多线程、独占进程状态或需要强制终止的包优先使用独立进程。候选初始化失败保留旧服务，但不能撤回任意导入副作用。

## 开发者看到什么

### 插件作者

对象的 `n` 初值为 41 时，Python 调用 `rutis.atomic_add(x, "n")` 或 JS 调用 `rutis.atomicAdd(x, "n")` 都返回 `42`，并修改原对象。字段为字符串时报错内容包含 `expected safe integers`，失败的加法保留旧值。函数稍后抛错时，已完成的写入仍可见。

目录内可以只有已安装的包。需要组合服务时，Python 的调用写作 `rutis.call("versions", "major", "2.3.4")`，返回 `2`。只允许调用行已经注入的服务。

服务启用 `"batch": true` 后，Python 调用 `rutis.call_many("versions", "major", [["3.2.1"], ["7.0.1"]])` 返回 `[3, 7]`，JS 调用 `rutis.callMany("words", "intcomma", [[1000], [2000]])` 返回 `["1,000", "2,000"]`。最多 1024 行，超出时报 `expected up to 1024 argument lists`。按顺序执行，抛错停止，已产生的副作用不会回滚。

Python 直接传 `bytearray(1024)`，Node 直接传 `Buffer.alloc(1024)`，C++ 可以移动传入字节 vector。Python 的可写借用尚未结束时尝试扩容会得到 `BufferError: Existing exports of data: object cannot be re-sized`。将视图传到 stdio 或进程协议会报 `shared buffer requires an in-process call`。详见[共享规则与验证](../cpp/bench/embedded-native.md)。

### 组装者

`pypkg:words` 读取 runtimes.pypkg.modules.words 的 root 和 module。配置缺失时具体错误为 `missing package settings: words`。包没有公开函数时为 `no public functions: words`。

为可信无状态服务配置相同的 `"share": "helpers"` 可复用环境。组内共享模块全局变量。从共享服务调用其他服务时会看到 `shared package cannot call other services`。详见[测试和适用范围](../cpp/bench/embedded-opt.md)。

### 部署者

使用未打补丁的引擎时，建立跨堆环会报 `cross-heap cycles require the native GC build`。原生版回归会检查隐藏句柄，三堆混合环通过时输出 `jpj native retained, mutated, released`。维护者执行 `ctest -V -R embedded-drain`，用例会检查嵌套环和弱回调，插件接口保持不变。通过时脚本末行是 `PASS 120000 4096 [0, 4096, 0, 0] [0, 4096, 0, 0]`。

命令和实际运行输出见 [实验记录](../cpp/embedded.md)。选择普通 rutis-host 时不链接上述两个引擎。
