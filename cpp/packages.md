# Rutis 插件开发工具

[English](packages.en.md)

[Rust 插件指南](rust.md)介绍进程内 `rust-native` 和进程隔离 `rust` 两种包的创建、构建、发布和无工具链消费。Rust、C++ 和 Python 插件共用依赖解析、锁定、热更新与部署命令。

解压 Windows SDK 后，在 PowerShell 中执行以下命令。工具只依赖 Python 3.12+ 标准库。先把 SDK 的路径保存为变量，这样即使进入新项目目录也能继续使用。源码仓库中使用 `cpp/rutis.ps1`，先用 `python -B cpp/build_ftlc.py --release` 构建。CMake 安装目录提供相同的入口，Unix 用 `./rutis`。可以设置 `RUTIS_HOST` 选择宿主文件。

## 从新项目到独立部署

```powershell
$r = (Resolve-Path .\rutis.ps1).Path
$env:RUTIS_REGISTRY = Join-Path $PWD "registry"
& $r new shop
& $r -C shop plugin counter
& $r -C shop plugin welcome --lang py --uses counter
& $r new audit --kind cpp --listen counter.changed
& $r -C audit publish
& $r -C shop add 'audit@^1.0.0'
& $r -C shop check
& $r -C shop test
& $r -C shop invoke welcome.read
& $r -C shop dev --stdio
```

第一次调用输出 `1`。开发模式会启动全新宿主。在它的标准输入中逐行发送以下请求。编辑操作直接保存源码即可。

```json
{"op":"call","target":"welcome.read"}
{"op":"call","target":"audit.value"}
```

两次都得到 `rutis> {"ok":true,"value":1}`。将 shop/counter/plugin.cpp 里的 `+ delta` 改成 `+ delta * 2`。等待 reloaded 后，再发同样的请求，分别得到 3 和 2。用 `{"op":"inspect"}` 查询绑定和代次，用 `{"op":"shutdown"}` 退出。编译或迁移失败时，旧代继续运行。若提示 state busy，等待在途请求完成后再保存。应用退出后快照不保留。

```powershell
& $r -C shop bundle
Expand-Archive shop/dist/shop-1.0.0.zip -DestinationPath deployed
.\deployed\run.ps1 invoke welcome.read '[]'
```

新进程首次返回 `2`。直接运行 `.\deployed\run.ps1` 启动常驻服务。发布包包含源码、配置、宿主、已安装依赖和所需的 Rutis Python SDK。测试先在解压副本上运行，失败不会替换已有压缩包。Python 插件需要目标机有 Python 3.12+。FTLC 版内嵌编译器，CMake 版还需目标机的 C++20 工具链和相应系统动态库。只在可信项目上运行。配置会原样包含在部署内容中，请勿把密钥写入项目文件。

## SDK

```cpp
#include <rutis/module.hpp>
void plugin(rutis::Module& ctx) {
    if (ctx.handle("echo", "read")) {
        if (!ctx.arity(0, 1)) return;
        ctx.reply(ctx.arg_or(0, ctx.string("hello")));
    }
}
```

声明和调用使用同一入口。`handle`、`listen` 必须在声明时也能到达，避免在它们之前从 defining 分支直接返回。宏 RUTIS_MODULE_API 和 ctx.api() 对应源码接口主版本 1。已有的显式声明、配置、迁移和生命周期接口仍能使用。

| 场景 | 接口 |
| --- | --- |
| 服务与依赖 | handle、require、optional、has、methods、call、reply、fail、failed |
| 参数与值 | argc、arity、arg、arg_or、args、null、boolean/truth、integer/number、real/decimal、string/text、type、present |
| 对象与数组 | object、put、get、get_or、contains、key、list、append、at、size、parse、dump |
| 生命周期 | defining、starting、stopping、version、previous_version、state、save、schema、config、id、log、cancelled |
| 事件与定时器 | listen、emit、serial、bail、parallel、waterfall、next、timeout、interval、timer |

值句柄、字符串和 next 仅在回调期间借用。next 在 waterfall 监听器内只能调用一次。fail 后应返回，失败的回调不会提交 save。服务注入、事件、定时器和资源回收由宿主管理。FTLC 支持普通控制流、函数调用、字符串和数值常量，不支持任意全局数据、外部库、异常或完整 STL。

每个 tests/*.json 文件使用独立宿主，文件内按顺序调用并保留状态。可测试返回值或错误子串。例如做完上面的修改后，创建 shop/tests/flow.json 并重新运行 test。

```json
[
  {"call":"welcome.read","expect":2},
  {"call":"audit.value","expect":1},
  {"call":"counter.next","args":[1,2],"error":"wrong number of arguments"}
]
```

## 包、模块与版本

- 用 `new name --kind cpp`、`--kind py`、`--kind headers` 创建单插件包或头文件包。包名由小写字母开头，随后可用小写字母、数字和下划线。C++ 插件使用 name/plugin.cpp 和同目录头文件，Python 使用 name.py。头文件包用 include 目录，安装后可写 `#include <pkg/scale/step.hpp>`。compile_flags.txt 为编辑器提供 SDK 及包头文件路径。
- rutis.package.json 管理项目元数据、插件和依赖。rutis.json 管理运行配置，自动装配已安装的服务。rutis.lock 固定解析结果和 SHA-256。将这三个文件提交到版本库。.rutis 只放可再生的安装内容。
- `add ../audit` 按本地源码创建快照。源目录有修改时运行 update。可分发包的依赖使用仓库版本，目录仓库默认在用户目录的 .rutis/registry，支持 RUTIS_REGISTRY 和 --registry。publish 在该目录创建不可覆盖的 .rutispkg。没有网络发布或安装脚本。
- `add 'audit@~1.0.0'` 支持稳定三段版本、精确值、*、~、^。每个包选择一个同时满足直接和间接要求的版本，冲突时回溯。install 优先保留已有锁定版本，install --frozen 禁止更改锁与配置，update 重新解析。还原需要提供对应目录仓库或路径源。list 显示依赖，verify 对比已安装文件，remove 按依赖图清掉无用包。
- 发布新版本时修改 rutis.package.json 的 version 后 publish。开发宿主会监听已安装的模块和正在使用的头文件。配置、锁和安装树在候选依赖验证完成后才替换。源码编译或配置错误会阻止运行时切换，磁盘上仍保留作者的更改。不要直接编辑 .rutis。

## 升级失败与恢复

在已有应用中执行 `rutis update`，或用 `add`、`install` 替换已锁定的依赖时，使用配套版本的 SDK 和宿主。升级会在临时项目中**实际执行可信插件的启动逻辑**，包括 C++、Python 和两种 Rust 插件。只复制可打包的项目源文件和依赖。探测需要的资源若只在原目录可用，或者监听端口已占用，升级可能被拒绝。安装器不执行包安装脚本，消费预编译的 Rust 包不调用 Cargo。

- 没有运行中的宿主时，启动验证通过后才能提交。有多个使用同一 `rutis.json` 的本机 `rutis-host run` 或 `dev` 时，所有宿主都要接纳候选。项目内使用 `rutis.dev.json` 的开发宿主也参与。切换时请求可能短暂等待。每个宿主分别迁移自己的状态。
- 任一宿主拒绝或提交前写入失败，命令返回非零，恢复原有绑定、依赖树、配置、清单和锁文件。项目里的用户文件不会被安装器替换。无需联网或重新下载旧包。直接编辑本地源码的内容仍由作者保留。
- 安装器中断时，以 `rutis.lock` 的原子替换为界。替换前恢复旧版，替换后继续使用新版。下一条 SDK 命令在读取项目之前完成恢复。看到 `Recovery pending` 时先解除文件占用，再执行 `rutis verify`，成功会输出 `verified rutis.lock`。保留 `.rutis-upgrade`，不要手动删除备份、锁或 `.rutis-stage-hosts`。
- 该约定覆盖单机文件系统上的进程中断。旧宿主、自定义嵌入进程和其他机器不参与投票。嵌入方可以通过 `Host::load_transactional` 在提交前抛出异常否决候选。重启保留包版本，内存快照仍只属于当前会话。插件造成的外部写入、进程崩溃及断电损坏不在恢复范围内。

## 宿主扩展

安装 CMake 开发库后，使用 `find_package(rutis CONFIG REQUIRED)` 和 `rutis::rutis`。在 `<rutis/extension.hpp>` 中，Extension 组合版本、运行时适配器、原生服务插件、事件监听器和本地服务。使用 `HostBuilder{}.add(extension).build()` 创建宿主。executor 方法可注入执行器，inspect 返回已启用的扩展。API 主版本不匹配、重复名字和重复运行时前缀会被拒绝。扩展是源码接口，和宿主使用同一套工具链构建，不承诺跨编译器二进制兼容。完整示例见仓库 cpp/examples/extension。
