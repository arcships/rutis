# Public API decisions before the first RC

[中文](design-rc-api-2026-12-01.md)

Status: final, 2026-12-01. Revised after review to cover cancellation at expiry, runnable launcher and TypeScript examples, and mixed dependency waits. Baseline: v0.25.1. Issues: [#1475](https://github.com/arcships/rutis/issues/1475), #1485–#1490.

## Where things stand

Two Swift cleanups of 620 ms finished after 1.28–1.31 s with a 0.9 s shutdown budget. The guide already describes one budget for the plugins. The Rust host migration guide recommends five launcher functions outside the library's stated compatibility promise. Kotlin's JVM ABI includes implementation classes alongside the interfaces KSP emits into consumers. Rust waits, generated TypeScript services and mobile listeners each have an existing caller whose example can be made more precise.

## Decisions and rules

1. Time Swift session cleanup once, using a monotonic clock from the start of disposal. Visit rows latest first. On expiry, retire the remaining rows, remove their registrations, enqueue cancellation of their listeners and spawned tasks, discard pending effects and close the connection. An effect already running may finish later. Kotlin already shares this budget. Per-row timeouts multiply shutdown latency.
2. Support the existing paths and call signatures of `connect::SpawnPlugin` and `languages::{node,python,go,swift,bun}::launcher` (one function per language). Keep runtime discovery and CLI configuration implementation-specific. A new factory would make existing hosts migrate.
3. Support the documented Kotlin author APIs and the interfaces referenced by KSP output and the separate testing SDK. Keep the JVM and Android ABI dumps complete. Leave the current visibility of implementation classes such as `internal.Counter` and `internal.Queue` intact. Hiding them during this change would break external source.
4. Keep the Rust wait methods and error classifications. Await the handle for submitted work, call `running(limit)` to assert startup, or subscribe with `watch()` when a provider may arrive later. Dim uses the startup assertion in a test and a state subscription to detect session termination. Neither path needs an extra error category.
5. In the marked-services TypeScript example, type the existing context's service reads from the generated `Services` keys. Keep required/optional declarations and the dynamic context calls. This can be expressed entirely in a consuming project.
6. Keep port-zero discovery through the existing listener log. Swift and Kotlin tests already consume it; the checked RCP consumer supplies its own link. Reconsider an in-process bound-address result when an application needs to hand the address to another component before a connection arrives.

## What developers see

- **App owners.** With a one-second budget and the cleanups of `beta` then `alpha` taking 0.6 s each, Swift can report the following line for the second row. The App closes the connection. When `stop()` returns, the rows can no longer register work. Cancellation handlers, object destructors and an already-running effect can finish later. For a listener bound to port 41000, Swift's log callback receives `rutis: listening on ws://127.0.0.1:41000/rutis`; Kotlin's callback receives `listening on ws://127.0.0.1:41000/rutis`. Pass the URL to the peer.

  ```text
  rutis: gave up the cleanups of row alpha and those after it: they did not finish within 1s
  ```

- **Rust host owners.** Existing imports such as `rutis_host::languages::go::launcher` compile. With one required service and no provider, `(&view).await` can return `Ok(())` with state `Pending`; `view.running(limit)` immediately returns the row's diagnostic. For example, with the service type `rutis_api_review_probe::Missing` the message is `Consumer: waiting for rutis_api_review_probe::Missing (service missing)`. Register the service and the same view can reach `Active`. A pending row returns the diagnostic immediately when all unmet dependencies are `Missing`. If another provider is still loading, the wait can reach the deadline.
- **Plugin authors.** With the example's typed reader, `services.use('calendar')` yields a Calendar. TypeScript 6.0.3 reports `TS2345: Argument of type '"calender"' is not assignable to parameter of type '"calendar"'.` at a misspelled call. Correct the key. Unchecked optional reads still get TypeScript's possibly-undefined diagnostic. Kotlin source, generated adapters and existing clients continue to compile against the same declarations.
- **Deployment.** CLI output and session protocol stay compatible. The existing budget and service name are the only concepts needed by callers.

## Compatibility, migration and acceptance

Apps whose combined cleanups need more time can shorten them or increase the shared budget. Each of the other decisions preserves old call forms and binary entry points. Peer negotiation is unchanged. #1485 exercises success and expiry through App shutdown; #1486 compiles all five launcher calls and starts Node and Bun from an installed project layout; #1487 checks old Kotlin/Java/KSP consumers and the Android/JVM ABI; #1488 exercises a late provider and a mix of loading and missing dependencies; #1489 checks good, misspelled, optional and dynamic service calls; #1490 keeps the log covered by the existing listener tests.
