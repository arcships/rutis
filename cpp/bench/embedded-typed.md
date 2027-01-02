# C++、CPython 和 Node.js 的进程内传值

本页记录首版类型化接口的历史测量。当前复制条件、所有权和基准命令见[原生缓冲区](embedded-native.md)。

> 本文记录历史实验。复跑原命令请先[恢复快照](../archive/README.md)。现行维护范围见[切换说明](../../docs/design-cpp-transition-2026-12-31.md)。

[English](embedded-typed.en.md) · [安装与依赖](../embedded.md) · [设计](../../docs/design-embedded-packages.md)

进程内服务参数、返回值、批量结果和异步结果都直接通过 CPython C API 与 Node-API 转换为 `rutis::Value`。Core 仍处理注入、排队、调用环、超时和热更新。项目配置、外部 stdio 和进程协议保留原有编码。

## 开发者看到什么

**插件作者**　沿用原来的调用接口。支持空值、布尔、64 位有符号或无符号整数、有限浮点数、UTF-8 文本、数组、字符串键记录和字节视图。跨入 JS 时，超出安全整数范围的整数以 BigInt 表示。JS 返回的安全整数转换成整数。对象和字符串仍会构造目标语言的值，循环对象、深度超过 64 的值及不支持的类型会报错。

**宿主作者**　以下片段使用[测试插件](../tests/typed)。Python 调用者要注入 js。两处断言都成功时没有输出。

~~~cpp
auto data = rutis::Value::buffer(4096);
data.buffer_data()[12] = 42;
auto part = data.slice(12, 512);
auto result = host.call("py", "echo", rutis::Value::array({part}));
assert(result.buffer_data() == data.buffer_data() + 12);
~~~

~~~python
import rutis
data = rutis.buffer(4096)
data[12] = 42
view = rutis.call("js", "remember", data[12:])
assert data[12] == 17
~~~

~~~js
exports.remember = data => {
    data[0] = 17
    return data.subarray(1, -1)
}
~~~

- 零拷贝范围是 C++ 管理的字节存储。Python 获得可写 memoryview，Node 获得外部 Buffer。连续字节切片保留偏移量，跨语言传递和异步返回仅新建视图并保留存储引用。每个视图独立延长内存寿命，包括原插件重载之后。
- 第三方自行分配的 bytes、bytearray、普通 Buffer 和 Uint8Array 首次进入时复制到 C++。Python 的只读视图同样复制，非连续字节视图会被拒绝。第三方函数自身可能另作复制。
- 同一块内存可写。限可信插件，调用者负责同步并发访问，尤其是超时后仍在运行的调用。向 stdio 或独立进程直接发送共享视图会报 `shared buffer requires an in-process call`。

**维护者**　[原生回归](../tests/embedded_values.cpp)校验首地址、切片偏移、双向写入、批量、异步返回、两端重载、宿主关闭后仍能读、非法值和大整数。调用者临时禁用语言端 JSON 编解码后，控制台输出包括

~~~text
PASS frompy -> js pointer identity, slices, batch, reload
PASS fromjs -> py pointer identity, slices, batch, reload
~~~

## 普通调用与批量调用

Windows x64，GCC 16.2 Release，CPython 3.14.10，Node 26.15.0。新旧版交替各启动五次，关闭解释器共享。Python 调 npm semver 7.7.2 的 major，Node 调 PyPI humanize 4.12.1 的 intcomma，逐项验证。计时在调用方插件内，覆盖转换、路由、实际计算和返回，排除启动、准备输入与外层 stdio。每方向每版计 25,000 次独立调用和 250 批，每批 500 项。表中为单次或整批的中位数 / P95，单位 µs，P95 取最近秩。

| 方向 | 每批条数 | 旧 JSON | 类型化调用 | 中位耗时降低 |
|---|---:|---:|---:|---:|
| Python → Node | 1 | 40.80 / 83.9 | 28.60 / 64.7 | 29.9% |
| Python → Node | 500 | 687.75 / 1017.0 | 496.30 / 754.3 | 27.8% |
| Node → Python | 1 | 44.80 / 90.8 | 40.70 / 75.8 | 9.2% |
| Node → Python | 500 | 1805.00 / 2574.6 | 1612.80 / 2130.1 | 10.6% |

四服务工作集峰值约 84～85 MiB。25,000 次单调用累计宿主 CPU 时间分别从 1172 降至 906 ms、从 1344 降至 1109 ms。批量测试每个采样窗口只包含 10 批，Windows 进程 CPU 计数的步长约 15.6 ms。短窗口累计值分别为 172 → 313 ms 和 406 → 453 ms。不同轮次的尾延迟有波动。

把每次采样延长到 100 批，每方向共 2,500 批后，Python → Node 的累计 CPU 时间从 1688 降至 1250 ms，Node → Python 从 4703 降至 4219 ms。这轮每个采样窗口都远长于计数步长，评估批量 CPU 成本时采用这组数值。

## 大块数据

使用 2 个服务。Python 发往 npm @node-rs/crc32 1.10.6，Node 发往 PyPI crc32c 2.9.post0。两种算法不同，每个方向分别对照。每次都校验完整数据的校验和。旧版需要 Base64 转文本再传 JSON，计时包含编解码。新版对比普通字节数组的一次复制与直接使用共享存储。发送端预先分配并填充数据，计时从调用前开始，到校验和返回结束。每种配置、每个方向独立启动五次，按 64 KiB、1 MiB、8 MiB 顺序测 50、50、25 次。

| 方向 | 大小 | 旧版 Base64 + JSON，ms | 新版普通字节，ms | 共享中位数，ms | 共享 P95，ms |
|---|---:|---:|---:|---:|---:|
| Python → Node | 64 KiB | 1.042 | 0.129 | 0.082 | 0.335 |
| Python → Node | 1 MiB | 13.314 | 0.413 | 0.084 | 0.306 |
| Python → Node | 8 MiB | 106.266 | 2.596 | 0.489 | 0.683 |
| Node → Python | 64 KiB | 1.110 | 0.058 | 0.054 | 0.141 |
| Node → Python | 1 MiB | 11.406 | 0.440 | 0.111 | 0.229 |
| Node → Python | 8 MiB | 92.507 | 2.803 | 0.602 | 0.775 |

下表是同一宿主跑到 8 MiB 组结束时的进程工作集峰值，取五次启动的中位数，单位 MiB。该指标包含解释器、依赖和分配器保留的内存。

| 方向 | 旧版 | 普通字节 | 共享 |
|---|---:|---:|---:|
| Python → Node | 219.73 | 122.16 | 63.74 |
| Node → Python | 264.77 | 75.52 | 67.49 |

额外单独启动，复用 8 MiB 缓冲区每方向连续 10,000 次，每 100 次采样。Python → Node 工作集从 63.48 到 65.93 MiB，反向从 67.60 到 69.73 MiB。最后 3,000 次各自基本持平，不能据此推断所有长期负载。两方向累计 CPU 时间分别为 10.61 s 和 4.95 s。读数包含校验、回收和其他运行时线程。

同步调用也需要驱动 libuv 释放外部 Buffer。先前 512 次独立分配 512 KiB 的测试会积压约 256 MiB。修复后在关闭作用域、撤销调用上下文后驱动一次非阻塞事件循环，避免释放操作等到下一个异步请求。[回归](../tests/embedded_packages.py)覆盖连续分配和复用。另测 xxhash 3.6.0 和 isal 1.9.1，当前 Windows wheel 均拒绝加载至子解释器，仍需使用进程适配器。

## 复现

按[构建说明](../embedded.md)安装依赖。将 `$old` 指向上一版带批量调用的宿主，保留相邻的 libnode.dll。省略 `--before $old` 可只测当前版本。

~~~powershell
./cpp/embedded/verify.ps1
$w = 'target/embedded-runtime'
$exe = "$w/build/cpp/embedded/rutis-embedded-host.exe"
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/typed.json" --before $old
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/batch-cpu.json" --before $old --batch-cpu
python -B cpp/bench/embedded_typed.py $exe "$w/packages" "$w/reuse.json" --runs 1 --stress
~~~
