# Opting in to services-only calls between two mobile apps

[中文](design-mobile-app-services-2026-11-30.md)

Implemented in the Swift and Kotlin SDKs. Candidate build and acceptance results are tracked in [#1468](https://github.com/arcships/rutis/issues/1468).

Issue: [#1468](https://github.com/arcships/rutis/issues/1468). Downstream acceptance: [rutis-network#44](https://github.com/arcships/rutis-network/issues/44).

## 1. Where things stand

On 0.25.0 a Swift and a Kotlin `RutisApp` both report `connected` when connected to each other. Each offers to receive service announcements and waits for its peer to offer `events` before installing local plugins. Even an echo provider never reaches `apply`. The wait protects the ordinary host path. A host must be ready to receive `events.on` when a plugin registers a listener in `apply`. Downstream needs service calls in both directions with just the two devices. [Original race fix](https://github.com/arcships/rutis/commit/95fce1170794239ba572293a8a86e7d3d5b6203f) · [Downstream reproduction](https://github.com/arcships/rutis-network/pull/59)

## 2. The app's choice

The developer assembling each app explicitly passes `servicesOnly: true` in Swift or `servicesOnly = true` in Kotlin. The same option applies to built-in dial, listen and custom links. Keep the current constructor signatures and add overloads with a required Boolean parameter. Omitting the argument or passing `false` selects ordinary host behavior. Configure plugins requiring the unified event bus on a default host connection. Dial direction, relay use and network latency cannot express the developer's choice.

Only an opted-in app adds `app-services` to its protocol 5 `hello.capabilities`. This marker confirms that the peer selected the same behavior for this session. After existing version and endpoint checks and before reporting `connected` or running plugins, a supporting SDK checks that the settings match. If exactly one end opts in, an end implementing this design reports the configuration mismatch in §4. Ordinary language runtimes and hosts use their existing greetings. Admission belongs to the link. [Session protocol](protocol-session.en.md) · [Custom channels](design-mobile-custom-channel-2026-11-29.en.md)

## 3. Plugin startup and service announcements

- **Startup.** Once the greeting confirms both choices, the SDK immediately reconciles local plugins using existing `inject` rules. A provider with no required dependencies can run at once. Consumers wait only for their required services. Optional dependencies do not block them. Neither a peer `services` nor an `events` offer gates installation on this path.
- **Announcements.** Each end offers `services` as usual. A local `provide` is immediately usable locally. If the peer already offered `services`, send the announcement. Otherwise retain the current exports and announce them when the offer arrives. Either arrival order works. Withdrawing the offer pauses announcements to that peer. Withdrawing an individual service unloads plugins that require it.
- **Default host path.** Keep waiting for the host's first `events` offer before installing plugins. An earlier `services` offer cannot cause `ctx.on` to register too early.
- **Events and lifecycle.** Refuse event registration and dispatch at the point of use on a services-only connection, including dispatch through `filter`, as specified in §4. Each app owns its configuration and instances. Apply existing rules for service names, conflicts, withdrawals, disconnect cleanup and reinstallation. On stop, enqueue withdrawals and run local cleanups even if the other app has already exited behind a live relay. Check the choice on each new session. Old references cannot call new instances. [App integration §5](design-app-integration-2026-10-14.en.md)

## 4. What developers see

### App developers

Both constructors take the option explicitly. Each app supplies its own admitted `link`, with the description `rcp` in this example.

```swift
let app = try RutisApp(plugins: [echo, probe], link: link, id: "iphone", servicesOnly: true)
try await app.start()
```

```kotlin
val app = RutisApp(plugins = listOf(echo, probe), link = link, id = "pixel", servicesOnly = true)
app.start()
```

Once the settings match, the app logs `rutis: connected to rcp`. The connection state `connected` means the session has been established. The existing device log reports a plugin waiting for a dependency or failing to install. The examples below use `pixel` as the remote endpoint name.

| Situation | Exact output and action |
| --- | --- |
| Dial or custom link, settings differ, including opting in against an old app | `rutis: refused: incompatible (servicesOnly settings differ with pixel: enable it on both apps with updated SDKs, or use the default for a host); stopping`. Retries stop. Upgrade both mobile SDKs and enable the option on both apps, or use the default when connecting to a host. |
| A built-in listener receives the same mismatch | `rutis: refused: incompatible (servicesOnly settings differ with pixel: enable it on both apps with updated SDKs, or use the default for a host); listening`. Reject this session and continue accepting connections. |
| Both apps use the default constructor | On a supporting SDK, when an ordinary `runtime` peer offers only `services` and local plugins are waiting for host events, print once per session: `rutis: waiting for pixel to provide events (for two apps, enable servicesOnly on both)`. A later host offer of `events` still takes effect. |
| `probe` is missing a required service on a services-only connection | `rutis: plugin probe: waiting for android-echo`. Start the plugin providing that name. Report outstanding names in sorted order after reconciliation. During a wait, repeat only when the set changes. |

### Plugin authors

Use existing `provide` and `inject`. Each app has one provider that can start immediately and one consumer requiring a service from its peer.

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

Each consumer prints one line, `ping`. Event plugins use the existing `BindingError` and installation failure reporting. The errors below have no dedicated code or data.

| Call on a services-only connection | Exact result |
| --- | --- |
| `watch` calls `ctx.on("tick")` in `apply` | `rutis: plugin watch: BindingError: event tick needs a host that provides events`. Registration returns an empty disposer. Installation failure cleans up the services and effects created by this attempt. Other plugins proceed. |
| A running `watch` registers the listener | `rutis: registration of listener of tick in row watch failed: BindingError: event tick needs a host that provides events`. Registration fails and the plugin keeps running. |
| A plugin dispatches `tick` in any mode | The call throws `BindingError: event tick needs a host that provides events`. If a service method propagates the error, its RPC caller receives it. Connect the app to a host providing events when they are required. |

### People assembling plugins with rutis-host, deployers and link authors

Existing hosts use their usual connection rows and event plugins. Deployments involving two apps set the option at both ends. RCP connectors and transparent relays continue to provide the message channel.

## 5. Compatibility and migration

| Endpoints | Result |
| --- | --- |
| Two supporting apps, both opted in | Install according to local dependencies after the greeting and call services in both directions. |
| One end opted in, the other a new app using defaults, a 0.25 app or an ordinary host | A supporting app detecting the mismatch reports the §4 diagnostic before installation. An older end has only its original output. |
| A new default app connected to a 0.25 host | Full host event semantics, including a late offer of `events`. |
| Two default apps, neither opted in, or two 0.25 apps | Plugins keep waiting for an event host. After upgrading, explicitly enable services-only calls on both apps. |

Use the existing plugin API and session protocol versions. Compute the channel's minimum `maxMessage` from the actual greeting. At release, document the opt-in, the meaning of `connected` and the diagnostics in both language guides.

## 6. Implementation and acceptance

1. **Upstream SDKs.** In Swift and Kotlin, cover the two opt-ins, mismatched settings and the default host offering `events` late. Hold back the peer's `services` offer. First assert that the local provider has run `apply` once, a local dependent can use it and no announcement has been sent. Then release the offer and assert that the export is announced, the remote consumer starts and an RPC succeeds. Also cover an early offer, service loss and restoration, reconnection, stale references and §4 logs verbatim. Retain interop regression coverage with a real 0.25 host.
2. **Candidate builds.** Point both the downstream Kotlin composite build and SwiftPM Rutis dependency at the **same candidate commit**. Gradle selects its checkout through `RUTIS_SDK` / `rutisSdk`. SwiftPM must use a local package from that checkout or pin its revision to that SHA. In both environments, record and verify the full SHA actually resolved for each SDK. The #59 script defaults to cloning `v0.25.0` and the Swift package separately pins `exact: "0.25.0"`. Setting `RUTIS_SDK` alone cannot verify the fix. [Matrix script](https://github.com/arcships/rutis-network/blob/a3110572a6b4eab24a59240a6ca783fe896e2e09/scripts/test-rcp-host-matrix.sh#L6-L23) · [SwiftPM dependency](https://github.com/arcships/rutis-network/blob/a3110572a6b4eab24a59240a6ca783fe896e2e09/link/rcp/swift-host/Package.swift#L8-L11)
3. **Two results.** Once the candidate dependencies are wired up and both apps in the app-pair case opt in, run `RCP_REQUIRE_APP_PAIR=1 make integration-rcp-host-matrix` for **JVM ↔ macOS**. Separately install and run apps built from the same candidate on **Android Emulator ↔ iOS Simulator** at the same time, recording devices and OS versions. In each environment test direct and transparent relay connections and record each direction. Each direction must echo 17 MiB of nonuniform data intact over a 1 MiB channel, then return 1 from `count` on the same connection. On stop, each installed plugin cleans up once on both ends. Retain the four mobile-to-host controls. A desktop pass, a compile-only result or SKIP cannot satisfy the simulator run.
