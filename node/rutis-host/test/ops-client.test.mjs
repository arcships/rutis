import { test } from 'node:test'
import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { existsSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  AbortHandle,
  ERR,
  Host,
  NativeChannel,
  RUTIS_ABI_VERSION,
  RutisFFIError,
  abiVersion,
  createClient,
  loadNativeBinding,
  manifest,
  packBatch,
  ping,
  unpackBatch,
} from '../src/ops-client.mjs'

const enc = new TextEncoder()
const dec = new TextDecoder()

if (!process.env.RUTIS_NAPI_ADDON) {
  const buildDir = mkdtempSync(join(tmpdir(), 'rutis-napi-'))
  const addonPath = join(buildDir, 'rutis_napi.node')
  execFileSync('sh', [new URL('../scripts/build-napi.sh', import.meta.url).pathname, addonPath])
  process.env.RUTIS_NAPI_ADDON = addonPath
  process.on('exit', () => {
    try { rmSync(buildDir, { recursive: true, force: true }) } catch {}
  })
}

async function eventually(what, check, timeoutMs = 5000) {
  const deadline = Date.now() + timeoutMs
  for (;;) {
    const val = check()
    if (val) return val
    if (Date.now() >= deadline) throw new Error(`timed out waiting for ${what}`)
    await new Promise(resolve => setTimeout(resolve, 10))
  }
}

test('packBatch and unpackBatch encode [u32_le len][bytes]... frames and reject truncated buffers', () => {
  const frames = [enc.encode('alpha'), new Uint8Array(0), enc.encode('beta-frame'), new Uint8Array([0, 1, 255])]
  const packed = packBatch(frames)
  const unpacked = unpackBatch(packed)
  assert.equal(unpacked.length, frames.length)
  for (let i = 0; i < frames.length; i++) {
    assert.deepEqual(Array.from(unpacked[i]), Array.from(frames[i]))
  }
  assert.deepEqual(unpackBatch(new Uint8Array(0)), [])
  assert.throws(() => unpackBatch(new Uint8Array([1, 2])), err => err instanceof RutisFFIError && err.code === ERR.INVALID_PARAMS)
  assert.throws(() => unpackBatch(new Uint8Array([8, 0, 0, 0, 1, 2])), err => err instanceof RutisFFIError && err.code === ERR.INVALID_PARAMS)
})

test('createClient works cleanly over any mock native binding adapter', () => {
  const calls = []
  const mockBinding = {
    abiVersion: () => 1,
    manifestJson: () => JSON.stringify({ abi_version: 1, ops_version: '1.0.0', digest: 'a'.repeat(64), ops: [], schemas: {} }),
    callJson: (handle, op, paramsJson) => {
      calls.push([handle, op, JSON.parse(paramsJson)])
      if (op === 'system.ping') return JSON.stringify({ abiVersion: 1, opsVersion: '1.0.0', manifestDigest: 'a'.repeat(64) })
      if (op === 'channel.memoryPair') return JSON.stringify({ left: '10', right: '11' })
      if (op === 'channel.close') return JSON.stringify({ closed: true })
      throw new Error(`unexpected op ${op}`)
    },
    channelSend: () => {},
    channelSendBatch: (_ch, packed) => unpackBatch(packed).length,
    channelRecv: () => enc.encode('mock-frame'),
    channelRecvInto: (_ch, buf) => {
      const msg = enc.encode('ok')
      buf.set(msg)
      return msg.byteLength
    },
    channelRecvBatch: () => packBatch([enc.encode('m1'), enc.encode('m2')]),
    channelTryRecvBatch: () => new Uint8Array(0),
    streamOpen: () => ({}),
    streamNext: () => null,
    streamFree: () => {},
    fastOnSync: () => 1n,
    fastOff: () => {},
    fastBailInto: () => null,
    fastEmit: () => {},
    fastServiceRegister: () => {},
    fastServiceUnregister: () => {},
    fastServiceCallInto: () => 0,
    abort: () => {},
    drop: () => {},
  }

  const client = createClient(mockBinding)
  assert.equal(client.abiVersion(), 1)
  assert.equal(client.ping().manifestDigest, 'a'.repeat(64))
  const [left, right] = client.NativeChannel.memoryPair()
  assert.equal(left.sendBatch([enc.encode('x'), enc.encode('y')]), 2)
  assert.equal(dec.decode(right.recv(100)), 'mock-frame')
  const buf = new Uint8Array(16)
  assert.equal(right.recvInto(buf, 100), 2)
  assert.deepEqual(right.recvBatch().map(b => dec.decode(b)), ['m1', 'm2'])
  assert.deepEqual(right.tryRecvBatch(), [])
  left.close('done')
  left.drop()
  right.drop()
  assert.equal(calls.some(([, op]) => op === 'channel.memoryPair'), true)
})

test('live N-API binding: abiVersion, manifest, system.ping digest, and structured error envelopes', () => {
  const binding = loadNativeBinding()
  assert.equal(abiVersion(binding), RUTIS_ABI_VERSION)

  const m = manifest(binding)
  assert.equal(m.abi_version, 1)
  assert.equal(m.ops_version, '1.0.0')
  assert.match(m.digest, /^[0-9a-f]{64}$/)
  assert.equal(m.ops.length, 22)

  const pong = ping(binding)
  assert.equal(pong.abiVersion, 1)
  assert.equal(pong.opsVersion, m.ops_version)
  assert.equal(pong.manifestDigest, m.digest)

  assert.throws(
    () => createClient(binding).callJson(0n, 'unknown.op', {}),
    err => err instanceof RutisFFIError && err.code === ERR.INVALID_OP,
  )
  assert.throws(
    () => createClient(binding).callJson(999_999n, 'host.status', {}),
    err => err instanceof RutisFFIError && err.code === ERR.INVALID_HANDLE,
  )
})

const channelKinds = process.platform === 'win32' ? ['memory'] : ['memory', 'shm']
for (const kind of channelKinds) {
  test(`live N-API NativeChannel ${kind}Pair: send, recv, recvInto BUFFER_TOO_SMALL retry, batches, close`, () => {
    const [left, right] = kind === 'memory'
      ? NativeChannel.memoryPair()
      : NativeChannel.shmPair(65536)

    try {
      assert.deepEqual(right.tryRecvBatch({ maxFrames: 16, maxBytes: 4096 }), [])

      left.send(enc.encode(`${kind}-node-first`))
      assert.equal(dec.decode(right.recv(500)), `${kind}-node-first`)

      // recvInto BUFFER_TOO_SMALL leaves frame unread in channel.
      const msg = enc.encode(`${kind}-zero-alloc-node-frame`)
      left.send(msg)
      const tiny = new Uint8Array(4)
      let smallErr
      try {
        right.recvInto(tiny, 500)
      } catch (err) {
        smallErr = err
      }
      assert.ok(smallErr instanceof RutisFFIError)
      assert.equal(smallErr.code, ERR.BUFFER_TOO_SMALL)
      assert.equal(smallErr.needed, msg.byteLength)

      const reuse = new Uint8Array(64)
      const n = right.recvInto(reuse, 500)
      assert.equal(n, msg.byteLength)
      assert.equal(dec.decode(reuse.subarray(0, n)), `${kind}-zero-alloc-node-frame`)

      assert.equal(left.sendBatch([enc.encode('b1'), enc.encode('b2'), enc.encode('b3')]), 3)
      const drained = right.recvBatch({ timeoutMs: 500, maxFrames: 64, maxBytes: 65536 })
      assert.deepEqual(drained.map(b => dec.decode(b)), ['b1', 'b2', 'b3'])

      left.close('done')
      assert.equal(right.recv(200), null)
      assert.equal(right.recvInto(reuse, 200), null)
      assert.equal(right.tryRecvBatch(), null)
    } finally {
      left.drop()
      right.drop()
    }
  })
}

test('live N-API Host lifecycle, watch + abort cancellation, and fast EventBus / HostDispatch', async () => {
  const host = Host.start({
    config: { id: 'node-host' },
    localRuntime: { name: 'node' },
  })

  try {
    assert.equal(host.id, 'node-host')
    assert.ok(host.localChannel instanceof NativeChannel)

    const checked = host.check([])
    assert.equal(checked.ok, true)

    const reconciled = host.reconcile({ rows: [] })
    assert.deepEqual(reconciled.failures, [])

    const created = host.edit({
      action: 'create',
      id: 'node-row',
      name: 'node:./missing.mjs',
      disabled: true,
    })
    assert.equal(created.id, 'node-row')
    assert.equal(host.entries('node-row').length, 1)
    host.edit({ action: 'remove', id: 'node-row' })
    assert.equal(host.entries('node-row').length, 0)

    const status = host.status()
    assert.ok(status.runtimes.some(r => r.name === 'node'))

    const diag = host.diagnostics({ includeObservability: true })
    assert.equal(diag.shuttingDown, false)

    const ch = host.openChannel({ transport: 'memory' })
    ch.close('done')
    ch.drop()

    // Watch stream + AbortHandle cancellation.
    const abort = AbortHandle.create()
    const seen = []
    const watchDone = (async () => {
      for await (const ev of host.watch({ loader: true, abort, pollMs: 10 })) {
        seen.push(ev.kind)
      }
    })()

    await new Promise(resolve => setTimeout(resolve, 20))
    host.reconcile({ rows: [] })
    await eventually('loader_changed watch event', () => seen.includes('loader_changed'))
    abort.cancel()
    await watchDone
    abort.drop()

    // Fast EventBus: onSync, bailInto, reentrant emit & off, async emit delivery.
    const emitted = []
    const auditId = host.onSync('audit/log', payload => {
      emitted.push(dec.decode(payload))
      return null
    })
    let bailId = 0n
    bailId = host.onSync('auth/check', payload => {
      host.emit('audit/log', payload)
      host.off(bailId)
      return enc.encode(`ok:${dec.decode(payload)}`)
    })

    const out = new Uint8Array(64)
    const n = host.bailInto('auth/check', enc.encode('node-tok'), out)
    assert.equal(dec.decode(out.subarray(0, n)), 'ok:node-tok')
    await eventually('async emit via tsfn', () => emitted.length === 1)
    assert.deepEqual(emitted, ['node-tok'])
    assert.equal(host.bailInto('auth/check', enc.encode('node-tok'), out), null)
    host.off(auditId)

    // Fast HostDispatch service unified with status(), callServiceInto(), and host.call().
    host.registerService('kv', (method, payload) => {
      if (method !== 'echo') throw new Error(`bad method ${method}`)
      return enc.encode(`kv:${dec.decode(payload)}`)
    })
    assert.ok(host.status().services.some(s => s.name === 'kv'))

    const tiny = new Uint8Array(2)
    assert.throws(
      () => host.callServiceInto('kv', 'echo', enc.encode('ping'), tiny),
      err => err instanceof RutisFFIError && err.code === ERR.BUFFER_TOO_SMALL && err.needed === 7,
    )

    const fastLen = host.callServiceInto('kv', 'echo', enc.encode('ping'), out)
    assert.equal(dec.decode(out.subarray(0, fastLen)), 'kv:ping')
    assert.equal(host.call('kv', 'echo', ['json-arg']), 'kv:"json-arg"')

    host.unregisterService('kv')
    assert.throws(
      () => host.callServiceInto('kv', 'echo', enc.encode('ping'), out),
      err => err instanceof RutisFFIError && err.code === ERR.SERVICE_NOT_FOUND,
    )

    host.localChannel.close('done')
    const stopped = host.shutdown({ deadlineMs: 2000 })
    assert.equal(stopped.clean, true)
  } finally {
    host.drop()
  }
})

test('live N-API Host drop and Symbol.dispose without shutdown terminate spawned runtime processes', t => {
  if (process.platform === 'win32') {
    t.skip('POSIX process.kill(pid, 0) liveness probe requires Unix')
    return
  }
  const repoRoot = resolve(fileURLToPath(new URL('../../..', import.meta.url)))
  const nodeRuntime = join(repoRoot, 'node', 'rutis-runtime')
  const bunRuntime = join(repoRoot, 'bun', 'rutis-bun')
  const tmp = mkdtempSync(join(tmpdir(), 'rutis-node-drop-reap-'))
  // The Node runtime refuses to start without a package.json in the project dir (2002).
  writeFileSync(join(tmp, 'package.json'), JSON.stringify({ name: 'rutis-drop-reap', private: true }))

  const pidAlive = pid => {
    try {
      process.kill(pid, 0)
      return true
    } catch (err) {
      return err.code === 'EPERM'
    }
  }

  let rtName
  let runtimes
  if (existsSync(join(nodeRuntime, 'node_modules'))) {
    rtName = 'node'
    runtimes = { node: { project: tmp, runtime: nodeRuntime } }
  } else {
    try {
      const bunBin = execFileSync('which', ['bun'], { encoding: 'utf8' }).trim()
      rtName = 'bun'
      runtimes = { bun: { project: tmp, runtime: bunRuntime, program: bunBin } }
    } catch {
      rmSync(tmp, { recursive: true, force: true })
      t.skip('neither node/rutis-runtime dependencies nor bun is installed')
      return
    }
  }

  try {
    for (const mode of ['drop', 'dispose']) {
      const host = Host.start({ config: { id: `node-${mode}-reap`, runtimes } })
      host.waitReady(15000)
      const rt = host.status().runtimes.find(r => r.name === rtName)
      assert.ok(rt && typeof rt.pid === 'number', `expected live ${rtName} runtime pid`)
      assert.equal(pidAlive(rt.pid), true, `${rtName} pid ${rt.pid} should be alive before ${mode}`)

      if (mode === 'drop') host.drop()
      else host[Symbol.dispose]()

      assert.equal(pidAlive(rt.pid), false, `${rtName} pid ${rt.pid} leaked after ${mode} without shutdown`)
    }
  } finally {
    rmSync(tmp, { recursive: true, force: true })
  }
})
