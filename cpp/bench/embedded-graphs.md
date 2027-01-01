# Rutis 进程内对象视图

[English](embedded-graphs.en.md) · [构建](../embedded.md) · [原生字节](embedded-native.md) · [生命周期测试](../archive/original/tests/embedded_graphs.py)

> 本文记录历史实验。复跑原命令请先[恢复快照](../archive/README.md)。现行维护范围见[切换说明](../../docs/design-cpp-transition-2026-12-31.md)。

这是早期强制视图的实测记录。当前默认选路、双堆环回收和新测试见[写回规则与多运行时回收](embedded-stable.md)。

## 开发者看到什么

**组装者**　在调用方的模块条目里加 `"views": true`，例如 `"source": {"root":"a","module":"source","views":true}`。只影响这个调用方使用 `rutis.call` 发出的普通位置参数。默认仍按值传递。批量调用保持原来的整批验证和转换。也可只对一次调用使用 Python `rutis.call_view` 或 Node `rutis.callView`。改变可写别名语义之前需确认双方受信任。

**插件作者**　给 source 注入 sink。以下代码实跑的 `source.check` 返回 `[True, 8, True]`，无需分配共享内存、登记对象或手动释放。

~~~python
import rutis
def check():
    leaf = {"n": 7}
    root = {"left": leaf, "right": leaf, "items": [leaf]}
    root["self"] = root
    result = rutis.call("sink", "edit", root)
    return [result is root, leaf["n"], root["items"][1] is root]
~~~

~~~js
exports.edit = x => {
    if (x.self !== x || x.left !== x.right) throw Error("alias lost")
    x.left.n++
    x.items.push(x)
    return x
}
~~~

返回已接收的代理会还原同一个原对象。新建对象作为返回值时默认按值传递。要保留它的身份和环，可用 `return rutis.view(obj)`。视图不能通过 JSON 或跨进程协议传递，会报 `live view requires an in-process call`。

**C++ 嵌入者**　通过 `rutis::view(std::move(tree))` 交出只读的 C++ Value 树。移动保留存储，发布前会校验树。左值会先复制。使用 `view_get`、`view_set`、`view_size` 和 `view_text` 访问语言插件发布的句柄。改写 C++ 只读视图会报 `read-only C++ view`。C++ 回归输出 `PASS native graph cycles, read-only C++ tree, text and teardown`。

**运维者**　换代后，服务请求进入新插件。旧视图继续访问旧对象，直到最后一个引用消失。持续保留旧对象会保留对应解释器和线程。这条路径没有把旧对象迁移到新代码。没有强制终止失控原生扩展的保证。

## 哪些数据确实共享

| 输入 | 语义 |
|---|---|
| Python 精确的 dict、list，JS 普通对象、稠密 Array | 数据留在原堆。传递根句柄，按需读取子节点。双向写入、重复引用和循环边保留。接收端使用 JS Proxy 或 Python MutableMapping、MutableSequence |
| Python 长字符串，单字节或双字节表示 | 通过 [Node-API 外部字符串](https://nodejs.org/api/n-api.html#node_api_create_external_string_latin1) 借用不可变字符存储。V8 有权复制，`rutis.viewStats()` 返回本解释器累计的共享数与复制数。实测 ASCII、Latin-1、中文各一次返回 `[3, 0]` |
| JS 长字符串，无代理码元 | 原串保留在 V8。Python 得到延迟文本视图，长度直接读取。索引、连续切片只转换所取部分。调用 `str(x)`、编码、比较或其他字符串方法时会生成 Python 字符串 |
| 短于 256 个码元的字符串、Python 四字节字符表示、含代理码元的 JS 字符串 | 按值转换，避免切开 Unicode 字符。见 [CPython Unicode 存储](https://docs.python.org/3/c-api/unicode.html#c.PyUnicode_KIND) |
| 程序新写入的本地字典、数组及其字段 | 新值按值导入。指回同一所有者已有节点的代理恢复为原引用。数量、布尔值、键名和返回的键列表按值转换 |

第三方包如果依赖精确的 dict、list、str 类型或原生内部布局，应使用默认调用。视图仅覆盖字符串键、普通可枚举数据属性和已实现的数组操作。类实例、任意 getter、函数、稀疏数组、任意原生指针及完整 JS 数组 API 不在保证范围内。JS 数组支持读写、push、pop、shift 和 unshift。直接改变 length、制造空洞和 splice 会拒绝。字段操作在所有者线程上串行化，复合读改写没有事务性。

## 生命周期与安全边界

- 持有代理时由 C++ 保留 Python 强引用或 Node-API 引用。弱缓存保持代理身份。所有者同步等调用结果时只处理已发布对象的数据操作，普通服务仍走原来的准入和调用环检查。尚未开始的字段操作等待超过 2 秒会取消并报 `live view owner busy`。已开始的操作不保证撤销。
- 单个对象图的环留在同一个原生 GC 堆。接收方可写入回边，例如 `x.new = {link:x}`。跨两个独立堆的强根互持会报 `reciprocal VM ownership would leak a graph`。检查粒度是解释器，即使对象彼此独立也可能拒绝。把外部图的句柄写进另一个所有者时会报 `foreign graph edge`。不提供通用跨堆追踪 GC。
- 最后一个代理被 GC 后，释放操作排回原线程。Node 继续处理等待的终结回调。热更新会通知使用旧视图的解释器收集不可达对象。测试中显式 GC 用来观察可达性，业务代码不需要调用它。

## 实测结果

Windows x64，GCC 16.2 Release，MSVC 14.44 配套 V8 适配层，CPython 3.14.10 和 Node 26.15.0。上一版为自动共享原生字节的宿主。每种模式、方向和负载独立启动三次，交替先后次序。表内为插件内往返的中位数 / P95，单位 ms。工作集为三次进程峰值的中位数，单位 MiB。只计调用、桥接和实际包计算，排除输入构造和外部 stdio。每次校验结果。

| 方向 | 负载 | 上版按值 | 本版视图 | 峰值工作集 |
|---|---|---:|---:|---:|
| Python → Node | 小对象 | 0.0440 / 0.0928 | 0.0657 / 0.1554 | 63.65 → 64.98 |
| Node → Python | 小对象 | 0.0420 / 0.0933 | 0.0749 / 0.1457 | 65.69 → 64.93 |
| Python → Node | 4096 条取一条 | 5.9972 / 6.9830 | 0.2031 / 0.4639 | 73.36 → 64.52 |
| Node → Python | 4096 条取一条 | 7.1396 / 8.3263 | 0.1769 / 0.4111 | 79.56 → 65.27 |
| Python → Node | 遍历 256 个整数 | 0.0982 / 0.2004 | 5.3895 / 6.9464 | 62.96 → 63.84 |
| Node → Python | 遍历 256 个整数 | 0.1035 / 0.2321 | 5.3909 / 7.1005 | 64.52 → 65.92 |
| Python → Node | 长文本取头部和长度 | 1.1328 / 1.5461 | 0.0498 / 0.1724 | 67.90 → 65.44 |
| Node → Python | 长文本取头部和长度 | 1.5201 / 1.9354 | 0.0806 / 0.2113 | 64.07 → 61.30 |
| Python → Node | 直接传字符串做 CRC | 1.2876 / 1.7389 | 0.1789 / 0.4211 | 69.15 → 65.64 |
| Python → Node | Buffer.from + CRC | 1.4072 / 1.8278 | 0.3947 / 0.6670 | 69.11 → 131.25 |
| Node → Python | encode + CRC | 1.6924 / 2.1217 | 1.1050 / 1.3849 | 65.29 → 63.35 |

每种模式每个方向有 3000 个小对象、60 个稀疏访问、75 个完整数组遍历、300 个局部文本和每条 CRC 路径 225 个样本。用 npm semver 7.7.2 解析版本，用 PyPI humanize 4.12.1 格式化数字。文本长 1 MiB，ASCII 内容。全量校验分别使用 npm @node-rs/crc32 1.10.6 和 PyPI crc32c 2.9.post0。同一方向比较，两个校验算法不同。C++ 桥记录的 795 次长串进入 V8 均报告外部存储，包括预热。这不保证包内部无分配。

优先把字符串直接传给能接收字符串的包。显式 Buffer.from 会创建新的字节存储，这组实测峰值增至 131.25 MiB。每次访问容器字段都要在原线程执行。完整遍历的逐元素往返成本很高，小对象和密集数组优先使用默认按值路径。若数据本来就存为连续字节，使用原生字节共享。

## 环、GC 和热更新

每个方向另起进程，新建 10,000 个带自引用和重复子节点的图，另有 5 次预热。Python 在图内放置可弱引用的标记，Node 用 WeakRef 观察根对象。每次检查环与别名并调用真实包。循环后放下最后一个根，接收方和发送方分别触发 GC，第一轮探测两个方向都剩 0 个标记或根。进程 CPU 包含构造、弱引用跟踪、其他线程、GC 及外部命令处理。工作集采样顺序为预热后、循环结束、GC 后。

| 方向 | 中位 / P95，ms | 累计 CPU 秒 | 工作集 MiB |
|---|---:|---:|---:|
| Python → Node | 0.190 / 0.439 | 2.141 | 63.32 → 76.89 → 73.19 |
| Node → Python | 0.224 / 0.500 | 2.828 | 64.20 → 77.68 → 77.16 |

GC 后工作集仍高于起点。测试只证明这些弱引用已失效。分配器保留内存和观察用的弱引用也占用进程空间，有限次测试不能证明永不增长。

每方向重载来源插件 50 次。每次让接收方继续读写旧环，检查别名、长文本、数组和真实包结果。另测语法错误回滚及双方一起重载 5 次。计时从发出 reload 到验证结束，含 stdio。Python 来源中位 / P95 为 62.88 / 79.20 ms，Node 来源为 79.95 / 96.36 ms。两组线程均从 15 增至最多 16，最终回到 15。全部重载后工作集分别从 64.03 增至 77.75 MiB、从 63.95 增至 66.23 MiB。C++ 回归也在宿主关闭后读写保留的图并释放最后一个引用。

## 复现

先从旧版构建目录把宿主及配套 DLL 保存到 `target/embedded-graph/before`。补丁包中包含上一版源码补丁。省略 `--before` 则比较同一二进制的默认调用和视图模式。

~~~powershell
$w = "target/embedded-repro"
./cpp/embedded/verify.ps1 -Work $w
$env:PATH = "$(python -c 'import sys;print(sys.base_prefix)');C:/msys64/ucrt64/bin;$env:PATH"
$bin = "$w/build/cpp/embedded/rutis-embedded-host.exe"
$p = "$w/packages"
$out = "target/embedded-graph"
$old = "$out/before/rutis-embedded-host.exe"
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/compare.json" --launches 3 --before $old
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/direct.json" --direct --launches 3 --before $old
python -B cpp/bench/embedded_graphs_bench.py $bin $p "$out/stress.json" --stress 100 --launches 1
python -B cpp/tests/embedded_graphs.py $bin $p --rounds 50 --output "$out/reload.json"
~~~
