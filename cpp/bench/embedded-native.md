# Rutis 自动借用原生字节缓冲区

[English](embedded-native.en.md) · [环境与构建](../embedded.md) · [设计](../../docs/design-embedded-packages.md)

> 本文记录历史实验。复跑原命令请先[恢复快照](../archive/README.md)。现行维护范围见[切换说明](../../docs/design-cpp-transition-2026-12-31.md)。

## 开发者看到什么

**插件作者**　将 sink 注入 Python 调用者。下面的 check 返回 `[8, 99]`。双方直接使用原生对象，无需注册、显式分配共享内存或通知 Rutis 释放。C++ 移动字节容器后保留分配地址，断言成功时没有输出。

~~~python
import rutis

def check():
    data = bytearray(4096)
    data[0] = 7
    result = rutis.call("sink", "edit", data)
    result[0] = 99
    return [data[0], data[1]]
~~~

~~~js
exports.edit = data => {
    data[0] += 1
    return data.subarray(1)
}
~~~

~~~cpp
std::vector<uint8_t> bytes(4096);
auto* original = bytes.data();
rutis::Value data = std::move(bytes);
assert(data.buffer_data() == original);
~~~

**宿主作者**　自动选择由输入的存储方式决定。原来的 `rutis.buffer` 仍可用于需要独立于解释器的长寿命数据。传递参数不要求使用它。

| 原生输入 | 处理 |
|---|---|
| C++ 移动的 std::vector<uint8_t> 或 std::vector<std::byte> | 接管原有分配。左值传入时复制，避免悬空引用 |
| Python bytearray 及其可写连续字节 memoryview | 通过 [CPython 缓冲区协议](https://docs.python.org/3/c-api/buffer.html) 固定原始 bytearray，支持偏移切片 |
| 固定可写的 Node Buffer、Uint8Array、Uint8ClampedArray、ArrayBuffer | 保留 [V8 底层存储](https://v8.github.io/api/head/classv8_1_1ArrayBufferBase.html)和原分配器，切片按偏移共享 |
| Python bytes、只读或不连续字节视图、其他 Python 导出者、可调整大小或不可变的 JS ArrayBuffer | 复制为独立快照。不连续视图按 C 顺序展开 |
| 已分离的 ArrayBuffer、非字节宽度的类型化数组 | 拒绝。JS 分离后报 `detached byte buffer`，不支持的元素宽度报 `expected byte view` |

本轮实验按值转换其他标量、字符串和容器。当前默认行为见[写回规则与多运行时回收](embedded-stable.md)。只在可信代码中共享。调用者要同步写入，尤其是调用超时后。借用期间 Python 可以原地修改，扩容会报 `BufferError: Existing exports of data: object cannot be re-sized`。对端 GC 可能晚于函数返回。需要立即扩容或保留私有快照时可使用独立副本。

**运维者**　热更新后，新请求使用新一代。只要旧字节仍可达，旧解释器或分配器及执行线程就可能保留。末个引用释放时，回收任务交回原线程。旧代退出时通知持有视图的解释器回收不可达对象。普通业务代码无需手动调用 GC。长期保存跨代视图会延长旧代寿命。任意第三方扩展持有的全局引用不保证可自动打破。自建 Windows 宿主必须部署匹配版本的 rutis-backing.dll 和 libnode.dll。省略 CMake 的 RUTIS_NODE_HEADERS 时，Node 原生输入会复制。

## 原生输入的性能

Windows x64，GCC 16.2 Release，MSVC 14.44 适配 V8，CPython 3.14.10，Node 26.15.0。每组五次启动。对比[上一版](embedded-typed.md)普通字节输入、本版普通字节输入、本版显式分配。输入在计时前准备好。Python 发 bytearray 给 npm @node-rs/crc32 1.10.6，Node 发 Buffer.alloc 给 PyPI crc32c 2.9.post0。每次读取并验证全量校验和。两种算法不同，只在同一方向比较。64 KiB、1 MiB、8 MiB 分别为 50、50、25 个样本。单位 ms，前三列耗时为中位数。

| 方向 | 大小 | 上版普通输入 | 本版自动 | 本版显式 | 自动 P95 |
|---|---:|---:|---:|---:|---:|
| Python → Node | 64 KiB | 0.137 | 0.088 | 0.079 | 0.295 |
| Python → Node | 1 MiB | 0.424 | 0.093 | 0.109 | 0.280 |
| Python → Node | 8 MiB | 2.577 | 0.575 | 0.491 | 0.854 |
| Node → Python | 64 KiB | 0.058 | 0.056 | 0.060 | 0.145 |
| Node → Python | 1 MiB | 0.425 | 0.111 | 0.107 | 0.202 |
| Node → Python | 8 MiB | 2.726 | 0.541 | 0.592 | 0.824 |

运行到 8 MiB 组结束时，五次启动的工作集峰值中位数分别从 122.23 降到 63.85 MiB，从 75.58 降到 67.82 MiB。显式分配对应 63.87 和 67.70 MiB。测量包含解释器和回收开销。

## 普通调用和批量调用

独立四服务宿主，关闭解释器共享。Python 调 npm semver 7.7.2 的 major，Node 调 PyPI humanize 4.12.1 的 intcomma。每方向每版 25,000 次独立调用和 250 批，每批 500 个结果都校验。表内为插件内往返中位数 / 最近秩 P95，单位 µs，包含路由和实际计算，排除外部 stdio。

| 方向 | 条数 | 上版 | 本版 |
|---|---:|---:|---:|
| Python → Node | 1 | 29.8 / 65.4 | 28.2 / 62.7 |
| Node → Python | 1 | 40.3 / 82.3 | 40.1 / 72.7 |
| Python → Node | 500 | 507.3 / 796.1 | 485.9 / 714.7 |
| Node → Python | 500 | 1,601.1 / 2,347.6 | 1,642.8 / 2,531.5 |

小调用整体接近。Node → Python 批量中位耗时增加约 2.6%。大数据的收益不能直接套用到普通对象。

## 垃圾回收和热更新

另起进程，每方向复用同一个 8 MiB 原生对象 10,000 次，每 100 次采样。进程 CPU 包括其他线程和垃圾回收，短样本 CPU 计数可能为零。

| 方向 | 中位 / P95，ms | 工作集 MiB | 私有字节 MiB | 累计 CPU 秒 |
|---|---:|---:|---:|---:|
| Python → Node | 0.541 / 1.145 | 63.88 → 65.98 | 76.07 → 77.13 | 11.08 |
| Node → Python | 0.531 / 0.712 | 67.75 → 69.05 | 48.30 → 49.55 | 5.47 |

[生命周期回归](../tests/embedded_ownership.py)每方向热更新来源插件 50 次，接收方保留 64 KiB 切片，逐轮检查双向写入和全量校验和。计时覆盖显式重载和验证，包括外部 stdio。Python 来源中位 60.34 ms，P95 75.75 ms。Node 来源中位 76.65 ms，P95 93.66 ms。两组均从 15 个线程开始，最多 16 个，最终恢复至 15 个。最终工作集分别为 66.73 和 69.90 MiB，起始值 57.29 和 65.96 MiB。这是有限次运行的观察。

测试还覆盖 Python 视图提前释放、GC 后恢复扩容、Node 数组转移、语法错误回滚、往返视图被原调用者保留后同时重载两端。另有 [C++ 回归](../tests/embedded_values.cpp) 验证指针、池化切片、只读和可变长输入的快照、关闭宿主后读取和最终释放。

## 复现

按[构建指南](../embedded.md)准备工具链。将 `$old` 指向上一版类型化宿主，旁边保留 libnode.dll。只测本版时省略 `--before-typed $old`。

~~~powershell
./cpp/embedded/verify.ps1
$w = "target/embedded-runtime"
$exe = "$w/build/cpp/embedded/rutis-embedded-host.exe"
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/compare.json" --before-typed $old
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/stress.json" --stress --runs 1
python -B cpp/tests/embedded_ownership.py $exe "$w/packages" --output "$w/ownership.json" --rounds 50
~~~
