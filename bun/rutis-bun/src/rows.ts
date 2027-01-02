// What each row of this runtime provides now, by the id the host gave it
// (`rows.load`'s `id`): the test driver (`rutis-test`) answers `provided()`
// from here, as Python's test tool reads its runner's row, instead of
// waiting for the `rutis/service` events that cross the session afterwards
// (#1030). rutis publishes a row's services before it hears that the row
// loaded (`docs/guarantees.md`, `loader/announced-services`); the event that
// says so arrives a little later, so a test reading the events right after
// `load` may see none.
//
// It sits at the top of `src/`, not under `src/testing/`: a copy of this
// package's source (crates/rutis-bridge/tests/bun_runtime.rs) leaves the
// testing tool's folder out, and `runner` registers rows
// (docs/design-test-tool-definition-load-2026-11-01.md).
// Two generations can briefly share a public id during a transactional
// update. Expiring either must leave the other generation visible.
const rows = new Map<string, Map<string, () => string[]>>()

export function followRow(key: string, id: string, services: () => string[]): void {
  let copies = rows.get(id)
  if (!copies) rows.set(id, copies = new Map())
  copies.set(key, services)
}

export function forgetRow(key: string, id: string): void {
  const copies = rows.get(id)
  if (!copies) return
  copies.delete(key)
  if (!copies.size) rows.delete(id)
}

export function providedBy(id: string): string[] {
  const copies = rows.get(id)
  return copies ? [...copies.values()].at(-1)?.() ?? [] : []
}
