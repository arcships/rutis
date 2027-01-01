# 在 Rutis C++ 宿主里直接使用 PyPI 和 npm 包

[English](embedded.en.md) · [维护范围](README.md) · [示例](embedded/example/rutis.json) · [引擎实验归档](archive/README.md)

Windows x64 可用标准 CPython 3.14 和 libnode 构建独立的可选宿主，只适合受信代码。常规 C++ 宿主和进程插件无需内嵌语言引擎。

- 默认每代独享解释器或 Node 环境。非空的 `share` 在一次准备阶段按语言、根目录和组名合并服务。共享组串行运行，不能调用其他服务。
- `rutis.call` 自动选择传递方式。可变记录与数组可通过实时视图访问。设置 `"views": false` 使用普通值传递。设置 `"batch": true` 增加 `__rutis_many(method, rows)`，一次最多接收 1,024 组参数，批处理采用值语义。
- 兼容的字节缓冲区自动携带所有者，布局不兼容时会复制。视图可能在更新后继续保留上一代。及时释放无用视图有助于回收。
- 宿主追踪引擎之间仍有效的引用。若新增引用会使不同堆形成闭环，即使对象本身无环也保守拒绝，报错为 `cross-heap cycle rejected. Pass a value or release the previous view`。支持跨堆无环共享和单堆内部循环。见[生命周期回归](tests/embedded_values.cpp)。
- [垃圾回收实测](bench/embedded-closure.md)来自已归档的构建。当前交付物不包含跨运行时收集器，也没有固定停顿承诺。

## 复现

在仓库根目录使用 PowerShell 7、tar、VS 2022 Build Tools 的 MSVC x64 和 Windows SDK。V8 适配层单独使用 MSVC 编译。另准备 Windows CPython 3.14 x64（含头文件、导入库和标准库）、CMake、Ninja、MSYS2 UCRT64 的 GCC 和 OpenSSL、Node.js 和 npm。脚本默认查找 `C:/msys64/ucrt64`，支持 `-Toolchain`、`-PythonExe`、`-Work` 指定路径。选用新的 Work 目录可从空目录重跑。只有运行旧版对照时需要安装仓库中原有 Node 运行时的 npm 依赖。

```powershell
./cpp/embedded/verify.ps1
./cpp/embedded/verify.ps1 -Backing  # 可选的 V8 底层缓冲区适配器
# 在 node/rutis-runtime 安装依赖后，可选用 -Benchmark 复测。
```

脚本校验 NuGet 包 `Microsoft.JavaScript.LibNode.win-x64` 26.3.28，其中的 libnode 为 26.15.0。`-Backing` 另校验配套头文件，编译 [MSVC 适配器](embedded/CMakeLists.txt)。两种构建分别位于 `target/embedded-stock/stock` 与 `target/embedded-stock/store`。部署时带上配套的 Python 标准库、python314.dll、libnode.dll 与宿主依赖。第二种构建还要带 rutis-backing.dll。测试包安装在工作目录内。

自行构建时设置 `RUTIS_EMBEDDED_PACKAGES=ON`，将 `RUTIS_LIBNODE_ROOT` 指向 NuGet 解压目录。仅在需要适配器时设置配套的 `RUTIS_NODE_HEADERS`。旧缓存含 `RUTIS_NATIVE_GC_ROOT` 会停止配置，换一个新建目录即可。链接 `rutis::embedded`，创建 Host 前调用 `rutis::add_embedded_packages(registry)`。Windows 应用使用原生扩展时还需要 [Node 导出转发](embedded/CMakeLists.txt)。可执行文件独占 CPython 初始化。

## 开发者看到什么

### 组装者

脚本第一次运行时复制示例到工作目录。新开终端时将对应的 Python 3.14 目录加入 PATH，必要时把 `RUTIS_PYTHON_HOME` 设为该安装目录。默认工作目录的命令为

```powershell
$w = "target/embedded-stock"
$hostExe = "$w/stock/cpp/embedded/rutis-embedded-host.exe"
& $hostExe invoke display.show '[2500]' "$w/example/rutis.json"
```

```json
{
  "formatted": "7,500",
  "node_pid": 35692,
  "python_pid": 35692
}
```

两个 PID 每次可能不同，单次调用中必须一致。调用链从 [display.cjs](embedded/example/display.cjs) 到 [quote.py](embedded/example/quote.py)，后者直接调用 npm 的 semver.major，再由 display 调用 PyPI 的 humanize.intcomma。两个第三方包没有专用包装文件。Python 中的 `import rutis` 是宿主注入的模块，JS 使用全局 `rutis.call`。调用目标须在行的 inject 中声明。

### 插件作者

`pypkg:words` 对应 `runtimes.pypkg.modules.words`，`jspkg:versions` 同理。root 相对于项目，module 是可导入的 Python 模块名或由 Node createRequire 解析的包名或相对路径。每个入口默认按别名提供服务，service 可指定稳定服务名，watch 数组列出相对 root 的开发文件。未配置 words 时会看到 `missing package settings: words`，没有公开函数时为 `no public functions: words`。

自动发布 Python 模块公开例程和 JS 可枚举的公开函数，JS 函数型默认导出使用 default。使用位置参数，支持类型化值、字符串键对象和字节视图。没有通用类实例、函数引用、Map/Set、关键字参数或完整 ESM 异步模块加载。只对 `require` 可加载的入口做了验证。API 对宿主是同步的，Python awaitable 与 JS Promise 在本代执行线程上等待完成。没有实现常驻后台 asyncio 或 libuv 服务、强制抢占和任意对象图迁移。

### 运维与部署

`& $hostExe dev "$w/example"` 监听 watch 文件。也可以在 run --stdio 中显式请求 reload。重载使用新的子解释器或 Node 环境，先装载候选并枚举方法。测试注入的错误包含 `invalid syntax (pyflow.py, line 1)` 和 `SyntaxError: Unexpected identifier 'valid'`，此时旧函数可继续调用。磁盘坏文件需要修复，导入产生的外部副作用也不能自动回滚。

要切换依赖，先在独立目录安装另一版，再在启动配置中预声明两套模块条目并设置相同 service。将行的 name 指向另一条目再重读配置。沿用原宿主的限制，直接修改 runtimes 设置需要重启。单独的模块缓存与依赖目录无法隔离进程崩溃、恶意代码或所有原生库的静态变量。对不兼容的包显式选用独立进程，没有静默降级。

## 生态和性能验收

[功能回归](tests/embedded_packages.py)在同一 PID 内同时运行 humanize 4.12.1 / 4.13.0 和 semver 7.7.2 / 7.7.3。切换使用中的两行后，未变行不换代，重启读回新版。另测了 Promise、Python 协程、未注入服务、不支持的返回值类型、异常后的下一次调用和 Node 误取父目录依赖。Node 通过同步模块解析钩子拒绝入口及传递文件依赖逃出 root。Python 使用不自动加载 site 的隔离配置，标准库仍可用。

| 实际用例 | 进程内 | 现有独立进程 |
|---|---|---|
| humanize.intcomma 与 semver.major、satisfies | 直接枚举包方法 | 基准程序生成通用 SDK 入口 |
| 同名 Python 包两版 | 两个子解释器各自正确 | 共享 Python 进程先加载 4.12.1，再改查找路径仍为 4.12.1 |
| 同名 npm 包两版 | 两个独立环境各自正确 | 按两个包根创建 require，均正确 |
| ws 8.23.4 创建并关闭无监听服务器 | 通过 | 通过 |
| @node-rs/crc32 1.10.6 原生扩展 | 两个环境及换版后校验通过 | 通过 |
| Pillow 12.1.1 创建图片 | `module PIL._imaging does not support loading in subinterpreters` | 通过 |

### 优化前的基线

[性能对照](bench/embedded.py)使用 Windows x64、GCC 16.2 Release、CPython 3.14.10、Node 26.15.0。两种构建交替各启动 5 次，每次运行四个服务。每个方向每次 5 批，每批从宿主发出一个请求，在插件内部串行执行 500 次跨语言调用，包含数据转换、实际包计算与一次 stdio 往返。每种语言每次 5 次显式重载，计时包含写文件、reload 及首次正确跨语言结果。下表为中位数，括号内是 25 个样本的 P95。自动 dev 监听还含 500 ms 稳定等待，另一次实跑 Python 628 ms，JS 659 ms，包含轮询验证。

| 四服务场景 | 进程内 | 现有独立进程 |
|---|---:|---:|
| 启动到就绪，ms | 298.56 | 460.12 |
| Python → Node 500 次，ms | 47.89 (58.70) | 145.01 (174.80) |
| Node → Python 500 次，ms | 49.94 (62.22) | 181.80 (202.44) |
| Python 改动到验证，ms | 62.46 (78.21) | 169.87 (171.80) |
| JS 改动到验证，ms | 78.68 (94.16) | 248.08 (263.33) |
| 每轮 5,000 次跨语言调用的进程树 CPU 时间，ms | 328.12 | 1,671.87 |
| 预热后进程数 / RSS / 私有字节，MiB | 1 / 83.92 / 63.09 | 3 / 141.80 / 149.85 |
| 最后重载后 250 ms 进程数 / RSS / 私有字节，MiB | 1 / 97.46 / 76.12 | 5 / 286.42 / 309.64 |

采样覆盖宿主与当时所有子进程，RSS 相加可能重复计算共享页。进程版刷新部分行后，未更新的行仍使用原运行时。以上是时间点快照，不能推断峰值或长期泄漏。原生扩展兼容性另跑，不在内存计时路径中。

[规模对照](bench/embedded_scale.py)只重复加载同版本的 humanize 和 semver，各占一半，每种规模启动 3 次并逐行验证，取中位数。进程内每个实例每代独立分配执行线程和解释器，进程版每种语言共享一个进程。

| 服务数 | 进程内启动 ms / RSS MiB | 独立进程启动 ms / RSS MiB |
|---:|---:|---:|
| 2 | 197.15 / 63.02 | 413.44 / 141.33 |
| 8 | 449.40 / 124.66 | 470.22 / 142.80 |
| 16 | 747.64 / 204.98 | 518.35 / 146.87 |
| 24 | 1069.52 / 285.00 | 515.65 / 146.83 |

少量高频调用、需要不同版本的可信服务适合本实现。大量同依赖服务可以复用原进程方案。该观察只适用于本机和这组包。当前没有按依赖集合自动共享解释器。原始数据位于工作目录的 results.json 和 scale.json。
