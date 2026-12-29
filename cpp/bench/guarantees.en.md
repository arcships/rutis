# C++ regression evidence

[中文](guarantees.md) · [Original registry](../../docs/guarantees.en.md) · [Measurements](framework.en.md)

Run `python -B cpp/build_ftlc.py --test` from the checkout. Each row points to a test file and a searchable anchor. The test runner checks that both tables follow the original registry. Check the test output for any skipped SDK. The register contains 41 framework entries and one additional SDK timer entry. The two remote entries use [remote.py](../tests/remote.py) with independent processes on loopback. Protocol clients stand in for device apps.

An entry means a scenario is exercised. It does not establish every scheduling interleaving, historical binary combination, Cordis Promise behavior, remote path, language SDK or operating system in the Rust guarantee. The owner drives the native loop. Other threads can signal cancellation during apply. Callbacks that ignore the token delay unload. No Rust ABI is implied.

| Guarantee | Test and anchor | Scenario |
| --- | --- | --- |
| `core/D6` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | Early release, concurrent joins of the same failure and a fresh generation |
| `core/D7` | [promises.cpp](../tests/promises.cpp) · `concurrent_unload` | Cancellation during apply, joined disposal, LIFO cleanup after apply returns |
| `core/D14` | [core.cpp](../tests/core.cpp) · `lifecycle` | Dependents retire first, unrelated rows continue |
| `core/D21` | [architecture.cpp](../tests/architecture.cpp) · `scopes` | Scoped generations and nested fallback |
| `core/D22` | [core.cpp](../tests/core.cpp) · `lifecycle` | Wait for missing dependencies, then start |
| `core/D28` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | Resources belong to their generation and join on unload |
| `core/D30` | [core.cpp](../tests/core.cpp) · `lifecycle` | Failed apply withdraws services and records cleanup failures |
| `core/D32` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | Failed validation preserves the old token and configuration |
| `core/features.errors` | [promises.cpp](../tests/promises.cpp) · `lifecycle` | Queued update and restart survive dropping the observer |
| `core/typed.lost-dependency-pending` | [promises.cpp](../tests/promises.cpp) · `lost` | Re-enter waiting if a binding disappears after gating |
| `events/lifecycle` | [instances.cpp](../tests/instances.cpp) · `hold` | Unload cancels a running listener and waits for its finally |
| `boundary/5.6` | [promises.cpp](../tests/promises.cpp) · `protocol` | Synchronous rejection path, limited Cordis Promise coverage |
| `boundary/5.8` | [promises.cpp](../tests/promises.cpp) · `protocol` | Explicit deadline sends cancellation and accepts a late acknowledgement |
| `events/hub-dispatch` | [instances.cpp](../tests/instances.cpp) · `from-python` | Host and Python dispatch in both directions |
| `events/hub-flat` | [instances.cpp](../tests/instances.cpp) · `flat` | Named delivery to two live scopes |
| `events/hub-lifecycle` | [instances.cpp](../tests/instances.cpp) · `counter-value` | No stale listeners after closing |
| `events/hub-bail` | [instances.cpp](../tests/instances.cpp) · `AsyncListener` | Reject async listeners, native sync short circuit |
| `events/hub-errors` | [promises.cpp](../tests/promises.cpp) · `ordered errors` | Ordered aggregate graph and isolation of emit failures |
| `events/mode-catalog` | [framework.py](../tests/framework.py) · `strict` | Reject invalid modes, policies and reserved names, check runtime mismatches |
| `events/node-links` | [remote.py](../tests/remote.py) · `node_links` | Node events, reload and disconnection |
| `events/one-bus` | [promises.cpp](../tests/promises.cpp) · `events` | Five modes, prepend, unregister and process filters |
| `events/old-peer-refused` | [architecture.cpp](../tests/architecture.cpp) · `transport` | Reject protocol 4 at handshake |
| `instance/subtrees.5` | [instances.cpp](../tests/instances.cpp) · `again` | Repeated close and reuse next to an unchanged sibling |
| `bridge/in-flight-call-fails-once` | [promises.cpp](../tests/promises.cpp) · `dead.sent` | Mid-call disconnect without replay |
| `bridge/no-call-on-a-dead-session` | [promises.cpp](../tests/promises.cpp) · `disconnected` | A dead peer receives no new calls |
| `bridge/grant-rollback` | [promises.cpp](../tests/promises.cpp) · `unsupported` | Late encoding failure undoes both grants in the batch only |
| `bridge/spawned-processes-own-channel` | [framework.py](../tests/framework.py) · `processes` | Independent process IDs and channels across host death |
| `bridge/sync-wait-cycle-refused` | [promises.cpp](../tests/promises.cpp) · `WaitGraph` | Three-runtime stack cycle and legal same-chain callback |
| `loader/edit-dry-run-first` | [instances.cpp](../tests/instances.cpp) · `move_to` | Eight nested edits, invalid parent, duplicate IDs and immutable layer |
| `loader/apply-failure-rolls-back` | [architecture.cpp](../tests/architecture.cpp) · `transaction` | Restore old instances on apply or commit failure |
| `loader/rows-gate-on-services` | [instances.cpp](../tests/instances.cpp) · `native-type` | Local type exemption and gating of unknown shared names |
| `loader/services-by-name` | [host.py](../tests/host.py) · `reader.now` | Named Python, Node and Go calls plus C++ embedding |
| `loader/row-unload-leaves-nothing` | [host.py](../tests/host.py) · `manager.remove` | Service and persisted row disappear after removal |
| `loader/reload-all-or-nothing` | [versions.cpp](../tests/versions.cpp) · `version1` | Module refresh, rollback and stale disk detection |
| `loader/instance-edits-all-or-none` | [instances.cpp](../tests/instances.cpp) · `second instance rejected` | Second candidate fails, both states and file bytes survive |
| `loader/instance-close-leaves-nothing` | [instances.cpp](../tests/instances.cpp) · `cascade close` | Child teardown when a parent closes, sibling survives |
| `loader/remote-runtime-lease` | [remote.py](../tests/remote.py) · `runtime_lease` | Python runtime, takeover and disconnect |
| `host/stop-on-signal` | [framework.py](../tests/framework.py) · `CTRL_BREAK_EVENT` | One cleanup on Ctrl-Break and exit 2 on shutdown timeout |
| `host/killed-host-leaves-no-runtimes` | [framework.py](../tests/framework.py) · `gone` | Kill an owned host and wait for its Python process to exit |
| `host/dev-failed-reload-keeps-old` | [framework.py](../tests/framework.py) · `syntax error here` | Python import failure preserves old code until a valid refresh |
| `host/reload-config` | [framework.py](../tests/framework.py) · `runtimes` | Reject restart-only identity, format and runtime changes, plus file watch |
| `sdk/managed-timers` | [promises.cpp](../tests/promises.cpp) · `timers` | Additional native one-shot, interval, self-cancellation and failure isolation |
