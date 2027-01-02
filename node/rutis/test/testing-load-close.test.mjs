import { test } from 'node:test'
import assert from 'node:assert/strict'
import { host } from '../src/testing.mjs'
import later from './fixtures/later.mjs'

test('unload joins a load inside apply before the next host reuses its services', { timeout: 15_000 }, async () => {
  let started, release
  const entered = new Promise(resolve => { started = resolve })
  const resume = new Promise(resolve => { release = resolve })
  const commands = { async register() { started(); await resume } }
  const h = host()
  const failed = assert.rejects(h.load(later, { services: { commands } }), /the host is unloaded/)
  await entered
  let closed = false
  const drain = h.unload().then(() => { closed = true })
  const again = h.unload()
  await new Promise(resolve => setImmediate(resolve))
  const premature = closed
  release()
  await Promise.all([drain, again, failed])
  assert.equal(premature, false)
  const next = host()
  await next.load(later, { services: { commands } })
  await next.unload()
})
