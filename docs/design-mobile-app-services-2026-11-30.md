# 两个移动 App 显式选择纯服务互调

[English](design-mobile-app-services-2026-11-30.en.md)

Swift 和 Kotlin SDK 已实现本设计。[#1468](https://github.com/arcships/rutis/issues/1468) 记录候选提交和验收结果。

Issue：[#1468](https://github.com/arcships/rutis/issues/1468)。下游验收：[rutis-network#44](https://github.com/arcships/rutis-network/issues/44)。

## 1. 要解决的问题

0.25.0 的 Swift 和 Kotlin `RutisApp` 互连后都显示 `connected`。双方只声明接收服务公告，却都等对端提供 `events` 才运行本地插件，连只做回显的 `apply` 都没有执行。这个等待保护着普通宿主路径：在 `apply` 里注册监听器时，宿主必须已经能接收 `events.on`。下游需要在只有两台设备时双向调用服务。[原竞态修复](https://github.com/arcships/rutis/commit/95fce1170794239ba572293a8a86e7d3d5b6203f) · [下游复现](https://github.com/arcships/rutis-network/pull/59)

## 2. App 的选择

组装 App 的开发者在两个 `RutisApp` 上都明确传入 `servicesOnly: true`（Kotlin 写作 `servicesOnly = true`）。同一选项适用于内置拨出、监听和自定义 link。保留现有构造器签名，新增带必填布尔参数的重载。省略或传 `false` 都选择现有宿主行为。使用统一事件总线的插件应配置在默认宿主连接上。拨号方向、中继和网络时延都无法表达开发者的选择。

每个显式启用的 App 在协议 5 的 `hello.capabilities` 中附加 `app-services`。这个标记确认对端为本次会话选了相同的边界。新版默认 App 不发送它。SDK 在现有版本和端点校验之后、报告 `connected` 或运行插件之前核对选项。只有一端启用时，支持本设计的一端按 §4 报告配置不匹配。普通 runtime 和宿主继续用现有 greeting。准入仍属于 link。[会话协议](protocol-session.md) · [自定义通道](design-mobile-custom-channel-2026-11-29.md)

## 3. 插件启动与服务公告

- **启动。** 双方选择得到确认后，SDK 立即按现有 `inject` 规则处理本地插件。无必需依赖的提供者当即运行。消费者只等自己声明的必需服务，可选依赖不阻塞。对端的 `services` 和 `events` offer 都不参与这条路径的安装判断。
- **公告。** 每端照常 offer `services`。本地 `provide` 立即可供本地使用。对端已经 offer 时发送公告，尚未 offer 时保存当前提供项，到达后补发。公告先于或晚于本地安装都有效。撤回 offer 只暂停向该端公告。撤回某个服务才会触发依赖它的插件卸载。
- **默认宿主路径。** 继续等宿主的首次 `events` offer 后再安装。即使 `services` 先到，`ctx.on` 也不会过早发往宿主。
- **事件与生命周期。** 纯服务连接上的事件注册与分发在调用处按 §4 拒绝，包括经 `filter` 的分发。每端管理自己的配置和实例，沿用既有服务命名、冲突处理、撤回、断线清理及重新安装规则。双方同时停止时，各端先发起服务撤回，再执行本地清理。即使对端已退出、中继仍在线，本地清理也能完成。重连时重新核对选项，旧引用不能调用新实例。[应用接入 §五](design-app-integration-2026-10-14.md)

## 4. 开发者看到什么

### 组装 App 的开发者

下面是拟新增的构造器用法。`link` 为应用自己的已准入连接器，示例中描述为 `rcp`。

```swift
let app = try RutisApp(plugins: [echo, probe], link: link, id: "iphone", servicesOnly: true)
try await app.start()
```

```kotlin
val app = RutisApp(plugins = listOf(echo, probe), link = link, id = "pixel", servicesOnly = true)
app.start()
```

模式匹配后打印 `rutis: connected to rcp`。`connected` 表示会话已建立。具体插件的等待或安装失败通过已有设备日志报告。下面以本端看到的对端名 `pixel` 为例。

| 情形 | 逐字输出及处理 |
| --- | --- |
| 拨出或自定义 link，两端选择不匹配，含显式连接旧 App | `rutis: refused: incompatible (servicesOnly settings differ with pixel: enable it on both apps with updated SDKs, or use the default for a host); stopping`。本次连接停止重试。连接两个 App 时升级双方 SDK 并在两端启用。连接宿主时使用默认选项。 |
| 内置监听端遇到相同的不匹配 | `rutis: refused: incompatible (servicesOnly settings differ with pixel: enable it on both apps with updated SDKs, or use the default for a host); listening`。拒绝本次会话，继续接受下一条连接。 |
| 两个 App 都用默认构造器 | 新版 SDK 遇到普通 `runtime` 对端只 offer `services`、应用有插件在等宿主事件时，每个会话提示一次：`rutis: waiting for pixel to provide events (for two apps, enable servicesOnly on both)`。稍后到达的宿主 `events` 仍然有效。 |
| 纯服务连接中 `probe` 缺少必需依赖 | `rutis: plugin probe: waiting for android-echo`。启用提供该名字的插件。一次对账后仍缺失才报，列出排序后的缺失名字，同一等待期间只在集合变化时打印。 |

### 插件作者

使用既有 `provide` 和 `inject`。两个 App 各有一个可立即启动的提供者和一个依赖对端服务的消费者。

```swift
import Rutis

@RutisService
public final class Echo: Sendable {
    public func reflect(_ text: String) async -> String { text }
}

let echo = Rutis.define(Plugin(name: "echo") { ctx in
    ctx.provide("ios-echo", Echo())
})
let probe = Rutis.define(Plugin(name: "probe", inject: ["android-echo"]) { ctx in
    let reply = try await ctx.use("android-echo").call("reflect", values: ["ping"], as: String.self)
    print(reply)
})
```

```kotlin
import arcships.rutis.*

@RutisService
class Echo {
    fun reflect(text: String): String = text
}

@RutisClient
interface RemoteEcho {
    suspend fun reflect(text: String): String
}

val echo = Rutis.define<Rutis.NoConfig>(name = "echo") { ctx, _ ->
    ctx.provide("android-echo", Echo())
}
val probe = Rutis.define<Rutis.NoConfig>(name = "probe", inject = listOf("ios-echo")) { ctx, _ ->
    println(ctx.use<RemoteEcho>("ios-echo").reflect("ping"))
}
```

两端的消费者各打印一行 `ping`。事件插件使用现有的 `BindingError` 和安装失败渠道。以下三种情形的错误均无专用 code 或 data。

| 在纯服务连接中调用 | 逐字结果 |
| --- | --- |
| `watch` 在 `apply` 中调用 `ctx.on("tick")` | `rutis: plugin watch: BindingError: event tick needs a host that provides events`。注册返回空的撤销函数。SDK 按安装失败清理这一轮产生的服务和 effect，继续处理其他插件。 |
| 已运行的 `watch` 再注册 | `rutis: registration of listener of tick in row watch failed: BindingError: event tick needs a host that provides events`。该监听器未注册，插件继续运行。 |
| 发送 `tick`（任一分发方式） | 调用抛出 `BindingError: event tick needs a host that provides events`。错误从服务方法传出时由 RPC 调用方收到。需要事件时，将 App 接到提供事件的宿主。 |

### rutis-host 组装者、部署者与 link 实现者

接现有宿主时沿用原连接行和事件插件。双 App 部署给两端配置上述选项。RCP 连接器和透明中继继续只交付消息通道。

## 5. 兼容与迁移

| 端点组合 | 结果 |
| --- | --- |
| 新版 App，两端都显式启用 | 握手后按本地依赖安装，双方可直接调用服务 |
| 一端启用，另一端为新版默认、0.25 App 或普通宿主 | 能识别不匹配的新版 App 在安装前给出 §4 诊断。旧端只具有该版本原有的输出 |
| 新版默认 App 接 0.25 宿主 | 使用完整事件语义，允许宿主稍后提供 `events` |
| 两个默认 App，均未启用或都运行 0.25 | 缺少事件宿主，本地插件继续等待。升级后需在两端显式启用纯服务互调 |

现有插件 API 和协议版本沿用。通道的最小 `maxMessage` 按实际 greeting 计算。发布时在两种语言的指南中给出启用示例、`connected` 的含义和上述诊断。

## 6. 实施与验收

1. **上游 SDK。** Swift 和 Kotlin 各覆盖双方选择、模式不匹配和默认宿主延迟提供 `events`。测试主动扣住对端的 `services` offer，先断言本地提供者已执行一次 `apply`、本地依赖者可用且尚无公告，再放行 offer，断言补发公告、远端消费者启动、RPC 成功。另测 offer 先到、服务撤回恢复、断线重连、旧引用失效及 §4 的逐字日志。保留与真实 0.25 宿主的互操作回归。
2. **候选版本。** 下游先把 Kotlin composite build 和 SwiftPM 的 Rutis 依赖**同时**指向同一候选提交。Gradle 用 `RUTIS_SDK` / `rutisSdk` 选检出目录，SwiftPM 用同一检出目录的本地包或锁到同一 SHA。两种测试环境都记录并核对两端实际解析的完整 SHA。#59 的脚本默认克隆 `v0.25.0`，Swift 包另锁 `exact: "0.25.0"`，单设 `RUTIS_SDK` 不足以验证修复。[矩阵脚本](https://github.com/arcships/rutis-network/blob/a3110572a6b4eab24a59240a6ca783fe896e2e09/scripts/test-rcp-host-matrix.sh#L6-L23) · [SwiftPM 依赖](https://github.com/arcships/rutis-network/blob/a3110572a6b4eab24a59240a6ca783fe896e2e09/link/rcp/swift-host/Package.swift#L8-L11)
3. **分两组出结果。** 接好候选依赖、在双 App 用例两端启用选项后，运行 `RCP_REQUIRE_APP_PAIR=1 make integration-rcp-host-matrix`，记录 **JVM ↔ macOS** 结果。再把同候选 SDK 构建的两个 App 分别装到 **Android Emulator ↔ iOS Simulator** 并同时运行，记录设备与 OS。每组都跑直连和透明中继，分别记录两个调用方向。每个方向经 1 MiB 通道完整回显 17 MiB 非均匀数据，同一连接随后调用 `count` 得 1，停止后两端已安装的插件各清理一次。保留移动端对宿主的四项对照。桌面成功、仅编译成功或 SKIP 均不能代替模拟器互调结果。
