import assert from 'node:assert/strict'
import { pathToFileURL } from 'node:url'
import { setTimeout as wait } from 'node:timers/promises'

const { Host, AbortHandle } = await import(pathToFileURL(process.env.RUTIS_CLIENT).href)
const rows = n => [{ id: 'foreign', name: 'py:plugin', config: { n } }]
for (let iteration = 0; iteration < 2; ++iteration) {
  const host = Host.start({ configPath: 'rutis.json' })
  const abort = AbortHandle.create()
  const seen = []
  try {
    host.waitReady(10000)
    const events = []
    const done = (async () => {
      for await (const ev of host.watch({ loader: true, abort, pollMs: 2 })) events.push(ev.kind)
    })()
    await wait(10)
    host.registerService('feedback', (method, payload) => {
      assert.equal(method, 'echo')
      const input = Buffer.from(payload).toString()
      seen.push(input)
      return Buffer.from('host:' + input)
    }, ['echo'])
    for (const n of [41, 42]) {
      host.reconcile({ rows: rows(n) })
      assert.equal(host.call('foreign', 'read', []), 'host:' + n)
    }
    assert.throws(() => host.reconcile({ rows: rows(13) }), /candidate refused/)
    assert.equal(host.call('foreign', 'read', []), 'host:42')
    assert.deepEqual(seen, ['41', '42', '42'])
    host.reconcile({ rows: [] })
    for (let i = 0; i < 100 && events.length < 3; ++i) await wait(5)
    assert.deepEqual(events, Array(3).fill('loader_changed'))
    abort.cancel()
    await done
    host.unregisterService('feedback')
    assert.equal(host.shutdown({ deadlineMs: 5000 }).clean, true)
  } finally {
    abort.drop()
    host.drop()
  }
}
console.log('ok', process.pid)
