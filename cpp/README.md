# Rutis C++20 底座（实验）

[English](README.en.md) · [底座设计决策与 Rust FFI 对照](../docs/design-cpp-core-2026-12-30.md)

> **实验范围** 本目录单独构建，未加入正式发行流程。协议、包格式、C++ API 和 Rust 原生入口都可能变更。现有应用继续使用已发布的宿主。只加载可信的源码与动态库，进程内插件拥有宿主权限。
>
> [验收与兼容性 #1522](https://github.com/arcships/rutis/issues/1522) · [FTLC #1523](https://github.com/arcships/rutis/issues/1523) · [升级恢复 #1524](https://github.com/arcships/rutis/issues/1524) · [Rust 原生插件 #1525](https://github.com/arcships/rutis/issues/1525)

首先用 CMake 构建并运行基础测试。FTLC 常驻前端、项目编辑和抢占调度有独立的构建入口。基准数据来自指定环境，不构成跨平台性能保证。

从零开发插件请先看[创建项目、安装依赖、热更新和打包](packages.md)，宿主扩展见[独立 CMake 示例](examples/extension/main.cpp)。

[Rust 插件](rust.md)支持 `rust-native:` 进程内动态库与 `rust:` 独立进程。两者都预编译分发，只有构建 Rust 的作者需要工具链。

`rutis::Core` 负责进程内插件和服务的生命周期。`rutis::Host` 把同一套生命周期用到本机进程和远端会话里的插件。`rutis-host` 是这个库的命令行入口。宿主由 C++ 实现，不链接 Rust、不运行 Cargo 或旧宿主。现有发行版仍走原来的发布流程。

## 构建与验证

### 直接加载 C++ 插件

标准宿主现在识别 `cpp:counter`。见[源码插件指南](modules.md)、[两个 C++ 插件与 Python 的项目](examples/modules/rutis.json)、[状态迁移示例](examples/modules/updates/counter-v2.cpp)和[验收测试](tests/modules.py)。仅对可信代码运行 `check`、`dev`、`run` 或 `invoke`。FTLC 在宿主进程内编译并链接模块。CMake 版需要平台编译器，加载临时共享库。重新加载按模块和受影响的消费者换代。插件通过显式状态快照迁移。

`Host::inspect()` 和 stdio 的 `inspect` 返回依赖绑定、代次、服务方法、模块文件和资源计数。应用发起的原生、进程和远程服务调用均可使用 `Host::call_async`。通过 `poll` 收取结果。插件内部的同步调用仍走原有等待环检测。可向 Core 或 Host 注入 `Executor`，也可运行 `python -B cpp/preempt/build.py --auto --entry cpp/src/main.cpp --workers 1 --spares 0 --out target/ftlc/modules-scheduler/rutis-host.exe` 构建带 FTLC 协程调度的源码宿主。内存模块自身没有自动插入抢占点。

### FTLC 开发构建

在 Windows 11 x64 的完整仓库根目录，用 64 位 Python 3.12+ 和 Git执行一条命令。首次需要联网，只在可信代码上运行。

```powershell
python -B cpp/reproduce_ftlc.py
```

命令在新建的临时目录复制所需源码，安装[锁定的工具链](ftlc.lock.json)和测试依赖，运行 Release 宿主 21 组测试、常驻编辑、项目增量编译、单工作线程调度和工具链异常回归。最后解压 SDK，调用两个 C++ 插件和一个 Python 插件，再用包内工具验证插件工作流。缺少必测结果或出现跳过都会失败。无需预装 FTLC、MSYS2、Node、Go、CMake 或 Rust。

- 成功时输出 `PASS verified upstream, tests and SDK` 和 ZIP 的绝对路径。`target/ftlc-repro/` 下有 `rutis-cpp-modules-win64.zip`、同名 `.sha256`、`build.log` 和 `report.json`。报告包含工具版本、各阶段耗时、上游前后摘要、整轮前端分析和各次编辑的原始计数、回退原因及服务返回值。脚本会在临时副本中切换文本换行方式，再次打包，要求两份 ZIP 摘要一致。普通宿主和实验宿主分开构建。SDK 仅含普通宿主，另两种开发宿主与调度实验在临时目录验证后清理。
- `--host-only` 只跳过独立编译器实验。首次成功后，加 `--offline` 使用已校验的下载文件和 npm 缓存，重新构建并测试。用 `--cache 路径` 指定或搬运缓存，默认是 `target/ftlc-repro/cache`。离线模式仍在本机运行网络回归。不会重用编译产物，也不会改动开发目录的 `node_modules`。
- [FTLC 0.4.27](https://github.com/rysana-os/ftlc/releases/tag/0.4.27) 使用提交 `7e7f8b3c66b0788b1460b643a3eeab1c93bbea28`。下载和缓存命中均校验 SHA-256。源码摘要对 `LICENSE` 和 `src/` 的文件按相对路径排序，逐行写入小写 SHA-256、两个空格、带正斜杠的 UTF-8 路径和 LF，再取 SHA-256。构建只对私有副本应用补丁。看到 `SHA-256 mismatch` 时按错误指明的路径隔离异常缓存，从可信上游重新获取。不要为通过检查直接改锁文件。
- 分发 SDK 时保留 Rutis 的 `LICENSE`、[FTLC 的 MIT 声明](https://github.com/rysana-os/ftlc/blob/7e7f8b3c66b0788b1460b643a3eeab1c93bbea28/LICENSE) `FTLC-LICENSE`、`docs/apache-2.0.txt` 和 [OpenSSL 许可](https://openssl-library.org/source/license/) `OPENSSL-LICENSE`。宿主嵌入了修改后的编译器。独立编译器、测试用解释器、Node 和 Go 工具链不随 SDK 分发。

#### 手动开发构建

Windows FTLC 版只在使用网络连接时加载 OpenSSL。将配套的 `libcrypto-{3,4}-x64.dll` 和 `libssl-{3,4}-x64.dll` 放在可执行文件旁，或设置 `$env:RUTIS_OPENSSL_DIR='C:\msys64\ucrt64\bin'` 指向可信的绝对目录。运行远端 Python 用例需安装 `websockets>=15`，WSS 用例要求 PATH 中有 `openssl`。

在仓库根目录运行 `.\cpp\build_ftlc.ps1`。Windows x64 需要 FTLC 0.4.27、配套源码、Python 3.10+ 和 Git。脚本读取环境变量 `FTLC`，然后查找 `target/ftlc/toolchain/ftlc.exe` 和 PATH。可用 `-Compiler` 覆盖。源码默认在 `target/ftlc/toolchain/upstream`，可设置 `FTLC_SOURCE`。仅需预链接插件与外部运行时的精简构建可加 `-WithoutModules`，此时只需 FTLC 二进制和 PowerShell。

```powershell
.\cpp\build_ftlc.ps1
.\target\ftlc\bin\rutis-host.exe --version
python cpp/build_ftlc.py --test
python cpp/build_ftlc.py --release --out-dir target/ftlc/release --test
```

默认使用 `-std=c++23 -O0 -j4 --cache=off`，发布构建使用 `-O3`。每次调用都会编译完整宿主。单函数修改的测试也会重新生成整个可执行文件。Windows 上测量编译和首次调用可运行 `python -B cpp/bench/ftlc_build.py`。详见[实测与复现](bench/ftlc.md)。

### 原生插件抢占调度实验

用 `python -B cpp/preempt/build.py --auto --test --workers 1 --spares 0` 验证自动调度。编译器自动识别可抢占循环，并在回调涉及线程绑定状态时限制迁移。见[调度推断](preempt/auto.md)和[单工作线程下的管道、磁盘、DNS、连接、锁与第三方库实测](preempt/extended.md)。

`--auto` 默认学习符合条件的第三方 DLL 导入的耗时，高频短调用预热后可在工作线程直调。直调后首次意外阻塞可能卡住工作线程。需要从第一次就隔离时使用 `--foreign-mode guarded`。见[适用范围、线程亲和性和偶发阻塞实测](preempt/learning.md)。

使用 `--async` 可开启 FTLC 异步抢占、跨线程协程迁移、工作窃取和有上限的阻塞补偿。见[使用条件、线程上限和对照测试](preempt/async.md)。

Windows x64 上可用 `python -B cpp/preempt/build.py --test --workers 1` 构建专用 FTLC 并运行死循环回归。编译器给指定插件的循环插入调度检查，宿主把多个有栈协程调度到有限的工作线程。普通构建继续使用原有线程池。见[用法、边界和实测](preempt/README.md)。

### 自动发现函数的 FTLC 项目宿主

Windows x64 下，从仓库根目录运行下面的命令，再直接保存 `cpp/src` 或 `cpp/include` 中的函数体。开发宿主保留 AST、类型表和调用图。对 `cpp/src` 中支持的单函数修改，宿主会在进程内只检查、编译和切换该函数，随后回收其旧版 AST、机器码和可证明不会逃逸的字面量。可能外借的字符串保留稳定地址。头文件修改仍需全量检查。日志中的 `mode=body` 表示单函数路径，`mode=full` 表示完整检查。无需登记函数，只应对可信代码启用。[支持范围、错误示例与实测](bench/project.md)。

Agent 可在可信的 `--project --stdio` 会话中[直接编辑常驻源码](bench/buffers.md)。打开的文件由宿主独占写入，关闭后释放。每次接受的修改都会在热切换前写入文件。

```powershell
python -B cpp/project/build.py
.\target\ftlc\project\rutis-project.exe dev cpp/resident/example --project
```

### 常驻 FTLC 开发宿主

在 Windows x64 上启动[常驻开发宿主](bench/resident.md)，直接保存 `transform.cpp` 或 `unavailable.cpp` 即可触发进程内编译、验证和热重载。只对可信代码使用。请看[使用方法和错误示例](../docs/design-cpp-resident-2026-12-28.md)。

```powershell
.\target\ftlc\resident\rutis-host-ftlc.exe dev cpp/resident/example --resident
```

### CMake 静态库和兼容性验证

需要 CMake 3.22 以上、C++20 编译器和 OpenSSL 开发包。

```sh
cmake -S . -B target/cpp -DCMAKE_BUILD_TYPE=Release
cmake --build target/cpp --config Release --parallel 3
ctest --test-dir target/cpp -C Release --output-on-failure
cmake --install target/cpp --config Release --prefix target/rutis-cpp
```

也可用 `-S cpp` 单独构建。只构建宿主和静态库可加 `-DBUILD_TESTING=OFF -DRUTIS_EXAMPLES=OFF`。Windows 本机验证使用 MSYS2 UCRT64 的 GCC 16.2 和 Ninja。把 UCRT64 的 bin 目录放到 PATH 前面并加 `-G Ninja`。为避开该版本静态 libstdc++ 的链接问题，MinSizeRel 在 MinGW GCC 16.2.0 上使用 `-O2`。

内核测试读取仓库的 `specs/config-schema/cases.json`。Python 3.12 以上开启嵌入、本机调用和文件监听测试。有 Go 1.24 以上时还会编译已有的 weather 测试插件。要开启 Node 22 以上的跨语言测试，先在仓库根运行下面的命令，再配置 CMake。

```sh
npm ci --prefix node/rutis-runtime --omit=dev --ignore-scripts --no-audit --no-fund
```

## 开发者看到什么

**FTLC 使用者**运行上述版本检查后会看到

```text
rutis-host 0.26.0-experimental (C++, protocol 5)
```

找不到编译器时脚本会打印 `FTLC not found. Supply --compiler path/to/ftlc or set FTLC.`。FTLC 的 Windows 版本通过 POSIX 接口启动子进程，运行时适配器负责识别盘符路径。

**C++ 应用开发者**可以直接运行 `target/rutis-cpp/bin/rutis-example`。它只使用进程内 C++ 插件，替换问候服务后，依赖它的插件重新启动。

```text
Hello, Ana!
Hej, Ana!
```

[示例源码](examples/native/main.cpp) 同时展示了如何把 C++ 服务提供给 Python。将安装目录加入外部项目的 `CMAKE_PREFIX_PATH`，用以下两行链接。

```cmake
find_package(rutis CONFIG REQUIRED)
target_link_libraries(app PRIVATE rutis::rutis)
```

在一个所有者线程上维护依赖图。直接嵌入内核时使用 `Core::reconcile_async(plugins)`，每轮调用 `Core::poll()`。使用 `Host` 时调用 `load(file)` 后持续驱动 `poll(timeout)`。调用插件前检查行状态或服务列表。`starting` 阶段新服务仅在候选组内可见。替换原生实现时修改 `revision`。

原生配置校验、`apply`、生命周期通知、定时器、服务调用和自动清理在工作线程上执行。同一代实例的回调串行，独立插件和不同代实例可以并行。按值保存 `Context`，它通过所有者线程访问依赖图。宿主要持续轮询，跨服务调用时避免持有共享锁。访问过期上下文会抛出 `plugin context expired`。清理时先停止必需消费者，再停止提供者。可选服务只绑定启动时已有的实例。

```cpp
// greeter 发布后，在所有者线程提交请求并保留句柄。
auto reply = host.call_async("greeter", "hello", rutis::Json::array({"Ana"}));
// 应用循环继续驱动其他插件，结果就绪后再读取。
while (!reply->done.load()) host.poll(std::chrono::milliseconds(10));
auto greeting = reply->get();  // 得到 "Hello, Ana!" 或抛出服务异常
```

对原生服务，Core 和 Host 的 `call_async` 都直接返回。提前 `get()` 会抛出 `call pending`。每代实例最多接受 16 个未完成的服务调用，超出时返回 `native service queue full`。线程池按需扩展到 64 个线程，最多保留 4 个空闲线程。内置适配器、协议分派和用 `Host::on` 注册的应用事件处理器仍在所有者线程执行。

原生同步调用等待时会继续驱动事件循环，默认超时 1 秒。`Host::set_call_timeout` 可调整时限，设为零取消时限。显式调用 `reconcile_transactional` 最多等待原生候选 1 秒，超时回滚。`reconcile`、`settle` 和初次 `Host::load` 会短暂等待，返回时仍可能有插件在启动。需要立即返回的事件循环使用 `poll`。

**插件开发者**可在 PowerShell 中直接使用仓库里的 Python SDK。用 `run` 启动的插件会执行本机代码，请只运行信任的项目。

```powershell
$env:RUTIS_PYTHON_PATH = "$PWD/python/rutis"
$bin = "$PWD/target/rutis-cpp/bin"
& "$bin/rutis-example.exe" cpp/examples/native/rutis.json
& "$bin/rutis-host.exe" check cpp/examples/local/rutis.json --strict
& "$bin/rutis-host.exe" dev cpp/examples/local
```

第一条运行命令调用 Python 的 welcome 服务，再由它调用进程内 C++ 服务，输出如下。

```text
["Hello, Ana!","Hello, Bo!"]
```

`dev` 读取指定目录的 `rutis.dev.json` 或 `rutis.json`，也能在缺少这两个文件时识别常规 Python 项目名、包入口和 Node 或 Bun 的 index 文件。自定义目录结构请显式填写行。修改示例的 `greeter.py` 或配置，保存稳定 500 毫秒后自动重载。只监听配置可用 `run <文件> --watch-config`。把 greeting 改成数字 7 会保留旧配置并打印下行。

```text
rutis-host: reload rejected: greeter: config: greeting should be a string, got 7; nothing changed
```

**宿主操作者**可用 `invoke <服务.方法> <JSON 参数数组> [配置文件]` 单次启动、调用并关闭。要连续操作同一进程，用 `run <配置文件> --stdio`，每行发送一个 JSON 对象。启动时和每次请求后都会收到以 `rutis> ` 开头的 JSON 响应。以下是本机示例的单次请求和响应。

```text
{"op":"call","target":"welcome.everyone","args":[["Ana","Bo"]]}
rutis> {"ok":true,"value":["Hello, Ana!","Hello, Bo!"]}
```

还支持 `{"op":"status"}`、`{"op":"reload","refresh":["greeter"]}` 和 `{"op":"shutdown"}`。没有声明的服务调用会失败，例如下行。

```text
rutis> {"error":"service absent is not available","ok":false}
```

**运行时接入者**可以在嵌入应用中注册一个前缀。下面的适配器复用 Python 的启动命令、入口解析和文件监听，配置里的 `custom:welcome` 会加载 Python 的 `welcome` 模块。

```cpp
rutis::RuntimeRegistry registry;
registry.add("custom", registry.at("py"));
rutis::Host host({}, registry);
```

重复注册会抛出 `duplicate runtime: custom`。自定义适配器返回 `RuntimePlan`，列出入口、可选的运行时命令和监听文件。每条命令仍须实现本机协议 5。传输层可以单独替换，内存传输测试覆盖握手、挂载、调用和卸载。协议版本错误会抛出 `memory: incompatible session, expected protocol 5`。

## 原生接口变化

`rutis::Json` 现在是 [`rutis::Value`](include/rutis/value.hpp) 的别名。它保留了本仓库使用的对象初始化、数组、读取、解析和序列化接口。旧版直接依赖 nlohmann 扩展的嵌入代码需要迁移并重新编译。配置写回保留键的插入顺序。会话层用独立的内部类型保存活引用，普通 JSON 对象不能创建这种引用。将活引用直接写成 JSON 会抛出 `cannot serialize a live reference as JSON`。

## 检查和重载

- 原生插件在 `Plugin::provides` 中声明服务和方法，例如 `p.provides = {{"greeter",{{"hello","sync"}}}};`。省略时按动态发布处理。`check` 在独立会话中读取声明，不调用任何插件的 `apply`。报告把确实缺少的服务放入 `missing`，依赖方尚无法启动的提供者放入 `blocked`，可能动态出现的服务放入 `dynamic`。严格检查拒绝未确认的动态依赖。导入模块仍会执行模块顶层代码。
- `Host::load(file)` 复用已描述的代码。改动源码后调用 `Host::load(file, {"greeter"})`。新进程只描述指定行和新增或切换入口的行。配置没变且依赖未受影响的行保留实例。只改配置时复用进程。多个版本同时服务不同的行时，状态中额外的运行时键带有 `@版本号` 后缀。最后一行退出后，宿主回收对应进程。
- `Host` 用 `Core::reconcile_transactional` 保留旧实例，候选通过检查和写盘后按启动逆序回收旧实例。依赖更新只调度受影响的必需消费者。`Core::rows_checked()` 返回工作队列累计出队次数。完整配置仍要解析、检查声明并比较所有行。直接调用 `Core::reconcile` 时，单行失败仍保留在诊断中。
- [上一次生命周期重构实测](bench/README.md)覆盖冷启动、依赖链、配置变更、源码重载、失败回滚和进程树内存。

## 节点和跨设备运行时

**宿主操作者**在两端设置相同的高熵令牌。监听方使用 `RUTIS_TOKEN_DEVICES`，拨号方使用 `RUTIS_TOKEN_OFFICE`。变量名取连接行 ID 的大写形式，连字符转为下划线。令牌放在进程环境中。每台机器保存一份 `rutis.json`。先在 office 启动 `rutis-host run`，再启动 main。将示例域名换成证书覆盖的实际主机名。

```json
{
  "id": "office",
  "listen": [{"name":"public","address":"0.0.0.0:7443","cert":"server.pem","key":"server.key"}],
  "runtimes": {"py": {}},
  "rows": [{"id":"devices","name":"rutis-host/listen","config":{"listener":"public"}}]
}
```

```json
{
  "id": "main",
  "rows": [
    {"id":"office","name":"rutis-host/dial","config":{"address":"wss://office.example.com:7443/rutis"}},
    {"id":"scanner","name":"office:py:scanner","config":{"dpi":300}}
  ]
}
```

监听方输出 `rutis-host: listening on public 0.0.0.0:7443`，接入后输出 `devices: connected main`。拨号方输出 `office: connected`。使用端口 0 时日志给出实际端口。缺少监听令牌时会看到 `rutis-host: devices: set RUTIS_TOKEN_DEVICES`。明文只允许回环地址，其他地址必须用 WSS。私有 CA 由拨号侧 `RUTIS_CA` 指向 PEM 文件。请只授权可信节点，节点可以调用共享服务、订阅事件并要求运行已部署的模块。

**插件开发者**在 office 预装 Python 模块 `scanner`。节点通过本机配置声明的运行时解析模块。连接远端独立语言运行时使用同一拨号行，入口改为 `office:scanner`，参见[节点指南](../docs/guide/nodes.md)。只共享各自的服务时可以省略 scanner 行。服务按名字查找，可经中间节点转发，实例或隔离服务、`rutis/loader` 不跨节点。节点事件只复制一跳。设备自带插件可以通过监听行接入，同一行的同 ID 新会话通过握手后接管，旧连接收到关闭码 4002。断线撤销服务和监听器，依赖方等待重连，不重放进行中的调用。

**嵌入方**在所有者线程调用 `Host::poll`，通过 `status()` 的 `connections` 和 `listeners` 查看异步连接状态。重试从 0.5 秒起指数退避，基准上限 30 秒，附加 ±20% 抖动。稳定连接 60 秒重置退避。认证失败等 30 秒，协议不兼容停止拨号。网络心跳默认每 10 秒一次，30 秒无响应断开。可用 `RUTIS_HEARTBEAT=10000,30000` 设置毫秒值。

其他线程可以提交 `Core::dispose`、`restart`、`update`、`request_stop` 或 `Host::request_stop`。释放和重启立即通知取消令牌，并发释放共享完成记录。读到 `done.load()` 为真后再读 `error`。配置更新时，受影响的原生消费者先使用私有服务验证候选。验证失败时旧实例继续运行。多个远程节点间没有分布式原子提交保证。

卸载会撤下服务，以 `plugin cancelled` 结束未完成的调用，等该代回调退出后按注册逆序清理。长任务应检查 `ctx.cancelled()`。关闭时给原生任务 100 毫秒退出时间，之后关闭旧消息队列。迟到的回调可释放自身资源，无法向新依赖图发布服务。可能跨越宿主关闭的资源需要按值捕获或共享所有权。拒绝退出的回调会长期占用工作线程和依赖资源。共享锁、CPU 耗尽和进程崩溃需要额外隔离。见[阻塞插件测试](tests/async.cpp)。

## 兼容性

- 本机使用协议 5 和带一次性凭据的回环 TCP。实测 C++、Python、Node 和 Go。Bun、Swift 有启动适配，未实测。Go 和 Swift 需要显式的 `binaries`。没有目录扫描或二进制空闲回收。
- 用 `create_instance(group, id, parent)` 启用模板，实例 id 在宿主内唯一。用 `status()` 查询、`call_instance` 调用、`close_instance` 关闭。未启用的模板不执行。每个副本独立发布声明的服务，可以用父实例提供的服务。关闭父实例会连同子树一起回收。
- 本机协议 5 支持同步与异步调用、回调、代理和部分带标签值。协商 `chunked` 后可以传输超过 16 MiB 的帧，默认重组上限为 256 MiB。`RUTIS_MAX_TRANSFER` 接受正整数字节数。可用 `Host::set_call_timeout` 显式设置调用期限。`--shutdown-timeout` 与 `RUTIS_SHUTDOWN_TIMEOUT` 单位为秒，默认 10 秒。
- 原生宿主通过 `on`、`off`、`dispatch` 参与事件总线。`Context::effect` 返回可复制的清理句柄。显式调用 `Disposer::dispose()` 会在调用线程等待共享的清理结果。
- 在 `run` 中注入 `rutis/loader` 后可用 `create`、`update`、`remove`、`set_disabled`、`set_inject`、`set_isolate`、`rename_module`、`move_to`、`reload` 和 `status`。创建和移动可指定父组与位置。嵌入应用调用 `enable_config_edits(true)` 开启持久化。`load_layers` 合并只读行层与可编辑项目。提交前检查磁盘旧版本和所有活动副本。不要在自身的调用链上卸载自己。
- 候选版本失败时恢复仍在运行的旧实例及其服务绑定。成功更新会新建受影响的实例。事务无法撤销文件、网络或共享对象上的副作用，也无法恢复已经崩溃的进程。运行时断开支持 `no`、`on-failure` 和 `exit`，重启要求插件声明保持一致。
- 暂不支持旧 Rust 原生动态库与原 Rust API、独立的控制套接字和类型生成。原有工作区和发布流程保留。

参见[按承诺编号整理的回归](bench/guarantees.md)与 [FTLC 实测](bench/framework.md)。
