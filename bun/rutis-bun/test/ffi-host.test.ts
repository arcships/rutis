import { describe, expect, test } from 'bun:test'
import { mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  AbortHandle,
  ERR,
  Host,
  NativeChannel,
  RUTIS_GLOBAL_HANDLE,
  RutisFFIError,
  abiVersion,
  getFFI,
  manifest,
  packBatch,
  ping,
  resolveLibraryPath,
  unpackBatch,
} from '../src/host.ts'
import { eventually } from './support.ts'

const enc = new TextEncoder()
const dec = new TextDecoder()

describe('rutis-ffi metadata and error handling', () => {
  test('loads librutis_ffi and matches ABI version, manifest, and system.ping digest', () => {
    expect(abiVersion()).toBe(1)

    const m = manifest()
    expect(m.abi_version).toBe(1)
    expect(m.ops_version).toBe('1.0.0')
    expect(m.digest).toMatch(/^[0-9a-f]{64}$/)
    expect(m.ops.length).toBe(22)

    const pong = ping()
    expect(pong.abiVersion).toBe(1)
    expect(pong.opsVersion).toBe(m.ops_version)
    expect(pong.manifestDigest).toBe(m.digest)
    expect(resolveLibraryPath()).toContain(process.platform === 'win32' ? 'rutis_ffi.dll' : 'librutis_ffi')

    // Structured per-call error envelopes: INVALID_OP, INVALID_PARAMS, INVALID_HANDLE.
    const ffi = getFFI()
    for (const [handle, op, params, code] of [
      [RUTIS_GLOBAL_HANDLE, 'unknown.op', {}, ERR.INVALID_OP],
      [RUTIS_GLOBAL_HANDLE, 'system.ping', { bad: 1 }, ERR.INVALID_PARAMS],
      [999_999n, 'host.status', {}, ERR.INVALID_HANDLE],
    ] as const) {
      let caught: RutisFFIError | undefined
      try {
        ffi.callJson(handle, op, params)
      } catch (err) {
        caught = err as RutisFFIError
      }
      expect(caught).toBeInstanceOf(RutisFFIError)
      expect(caught!.code).toBe(code)
      expect(caught!.retryable).toBe(false)
    }
  })

  test('packBatch and unpackBatch preserve ordered binary frames and reject truncated input', () => {
    const frames = [enc.encode('alpha'), new Uint8Array(0), enc.encode('beta-frame'), new Uint8Array([0, 1, 255])]
    const packed = packBatch(frames)
    const unpacked = unpackBatch(packed)
    expect(unpacked.length).toBe(frames.length)
    for (let i = 0; i < frames.length; i++) {
      expect(Array.from(unpacked[i]!)).toEqual(Array.from(frames[i]!))
    }

    expect(unpackBatch(new Uint8Array(0))).toEqual([])
    expect(() => unpackBatch(new Uint8Array([1, 2]))).toThrow(RutisFFIError)
    expect(() => unpackBatch(new Uint8Array([10, 0, 0, 0, 1, 2]))).toThrow(RutisFFIError)
  })
})

describe('NativeChannel', () => {
  for (const kind of ['memory', 'shm'] as const) {
    test(`${kind}Pair supports send, recv, recvInto BUFFER_TOO_SMALL retry, batches, and close`, () => {
      const [left, right] = kind === 'memory'
        ? NativeChannel.memoryPair()
        : NativeChannel.shmPair(65536)

      try {
        // Non-blocking drain on empty open channel returns empty list.
        expect(right.tryRecvBatch({ maxFrames: 16, maxBytes: 4096 })).toEqual([])

        // Single send + recv.
        const first = enc.encode(`${kind}-first-frame`)
        left.send(first)
        const gotFirst = right.recv(500)
        expect(gotFirst).not.toBeNull()
        expect(dec.decode(gotFirst!)).toBe(`${kind}-first-frame`)

        // recvInto into small buffer throws BUFFER_TOO_SMALL without dropping the frame.
        const msg = enc.encode(`${kind}-hello-zero-alloc-channel`)
        left.send(msg)

        const tiny = new Uint8Array(4)
        let caught: RutisFFIError | undefined
        try {
          right.recvInto(tiny, 500)
        } catch (err) {
          caught = err as RutisFFIError
        }
        expect(caught).toBeInstanceOf(RutisFFIError)
        expect(caught!.code).toBe(ERR.BUFFER_TOO_SMALL)
        expect(caught!.needed).toBe(msg.byteLength)

        // Reuse caller buffer of sufficient size; unread frame arrives intact.
        const reuse = new Uint8Array(64)
        const n1 = right.recvInto(reuse, 500)
        expect(n1).toBe(msg.byteLength)
        expect(dec.decode(reuse.subarray(0, n1!))).toBe(`${kind}-hello-zero-alloc-channel`)

        // Reuse same Uint8Array for a second frame.
        const msg2 = enc.encode('reused-buf')
        left.send(msg2)
        const n2 = right.recvInto(reuse, 500)
        expect(n2).toBe(msg2.byteLength)
        expect(dec.decode(reuse.subarray(0, n2!))).toBe('reused-buf')

        // Batched send (array + pre-packed) and batched recv / tryRecvBatch.
        const batchFrames = [enc.encode('f1'), enc.encode('frame-two'), enc.encode('f3')]
        expect(left.sendBatch(batchFrames)).toBe(3)

        const drained = right.recvBatch({ timeoutMs: 500, maxFrames: 64, maxBytes: 65536 })
        expect(drained).not.toBeNull()
        expect(drained!.map(f => dec.decode(f))).toEqual(['f1', 'frame-two', 'f3'])

        const prePacked = packBatch([enc.encode('p1'), enc.encode('p2')])
        expect(left.sendBatch(prePacked)).toBe(2)
        const tried = right.tryRecvBatch({ maxFrames: 64, maxBytes: 65536 })
        expect(tried).not.toBeNull()
        expect(tried!.map(f => dec.decode(f))).toEqual(['p1', 'p2'])

        // Clean close returns EOF (null).
        left.close('done')
        expect(right.recv(200)).toBeNull()
        expect(right.recvInto(reuse, 200)).toBeNull()
        expect(right.tryRecvBatch()).toBeNull()
      } finally {
        left.drop()
        right.drop()
      }
    })
  }

  test('channel close with rejected surfaces CHANNEL_REJECTED error', () => {
    const [left, right] = NativeChannel.memoryPair()
    try {
      left.close('rejected', 'auth denied')
      let caught: RutisFFIError | undefined
      try {
        right.recv(200)
      } catch (err) {
        caught = err as RutisFFIError
      }
      expect(caught).toBeInstanceOf(RutisFFIError)
      expect(caught!.code).toBe(ERR.CHANNEL_REJECTED)
    } finally {
      left.drop()
      right.drop()
    }
  })
})

describe('Embedded Host', () => {
  test('lifecycle: start with localRuntime, reconcile, edit, status, entries, diagnostics, check, openChannel, watch + abort, shutdown', async () => {
    const host = Host.start({
      config: { id: 'bun-host' },
      localRuntime: { name: 'bun' },
    })

    try {
      expect(host.id).toBe('bun-host')
      expect(host.localChannel).toBeInstanceOf(NativeChannel)

      // Dry-run check.
      const checked = host.check([])
      expect(checked.ok).toBe(true)
      expect(checked.issues).toEqual([])

      // Reconcile empty row layer.
      const reconciled = host.reconcile({ rows: [] })
      expect(reconciled.failures).toEqual([])
      expect(reconciled.issues).toEqual([])

      // Imperative edit: create a disabled row, inspect entries, update, remove.
      const created = host.edit({
        action: 'create',
        id: 'sample-row',
        name: 'bun:./nonexistent.ts',
        disabled: true,
        config: { flag: 1 },
      })
      expect(created.id).toBe('sample-row')

      const listed = host.entries('sample-row')
      expect(listed.length).toBe(1)
      expect(listed[0]!.id).toBe('sample-row')

      host.edit({ action: 'update', id: 'sample-row', config: { flag: 2 } })
      host.edit({ action: 'remove', id: 'sample-row' })
      expect(host.entries('sample-row')).toEqual([])

      // Status & diagnostics.
      const status = host.status()
      expect(typeof status.text).toBe('string')
      expect(Array.isArray(status.rows)).toBe(true)
      expect(Array.isArray(status.services)).toBe(true)
      expect(status.runtimes.some(r => r.name === 'bun')).toBe(true)

      const diag = host.diagnostics({ includeObservability: true })
      expect(diag.shuttingDown).toBe(false)
      expect(typeof diag.text).toBe('string')
      expect(typeof diag.pluginCount).toBe('number')

      // Open extra session channels (memory and shm) directly into the host.
      const sessionChan = host.openChannel({ transport: 'memory' })
      expect(sessionChan).toBeInstanceOf(NativeChannel)
      sessionChan.close('done')
      sessionChan.drop()

      const shmSession = host.openChannel({ transport: 'shm', shmRingCapacity: 65536 })
      expect(shmSession).toBeInstanceOf(NativeChannel)
      shmSession.close('done')
      shmSession.drop()

      // Watch stream + AbortHandle cancellation.
      const abort = AbortHandle.create()
      const seenKinds: string[] = []
      const watchTask = (async () => {
        for await (const ev of host.watch({ loader: true, abort, pollMs: 10 })) {
          seenKinds.push(ev.kind)
        }
      })()

      // Give watch stream a tick to subscribe, then trigger a loader event and cancel.
      await Bun.sleep(20)
      host.reconcile({ rows: [] })
      await eventually('loader_changed watch event', () => seenKinds.includes('loader_changed'))
      abort.cancel()
      await watchTask
      abort.drop()

      // Close localChannel so the embedded InProcessRuntimePlugin exits cleanly on shutdown.
      host.localChannel!.close('done')
      const stopped = host.shutdown({ deadlineMs: 2000 })
      expect(stopped.clean).toBe(true)
    } finally {
      host.drop()
    }
  })

  test('fast EventBus and HostDispatch: onSync, bailInto, reentrant emit/off, registerService, callServiceInto, host.call, status, unregisterService', async () => {
    const host = Host.start({ config: { id: 'bun-fast-host' } })

    try {
      const emitted: string[] = []
      const auditId = host.onSync('audit/log', payload => {
        emitted.push(dec.decode(payload))
        return null
      })
      expect(auditId >= 1n).toBe(true)

      let bailId = 0n
      bailId = host.onSync('auth/check', payload => {
        // Reentrantly emit an event and unregister self inside bail callback.
        host.emit('audit/log', payload)
        host.off(bailId)
        return enc.encode(`ok:${dec.decode(payload)}`)
      })
      expect(bailId > auditId).toBe(true)

      const out = new Uint8Array(64)
      const n = host.bailInto('auth/check', enc.encode('token-42'), out)
      expect(n).not.toBeNull()
      expect(dec.decode(out.subarray(0, n!))).toBe('ok:token-42')

      // Background emit delivered on Tokio worker must arrive safely with intact payload.
      await eventually('async emit delivery', () => emitted.length === 1)
      expect(emitted).toEqual(['token-42'])

      // Listener unregistered itself, so second bail returns null.
      expect(host.bailInto('auth/check', enc.encode('token-42'), out)).toBeNull()

      // Direct emit after bail also delivers safely.
      host.emit('audit/log', enc.encode('second-emit'))
      await eventually('second emit delivery', () => emitted.length === 2)
      expect(emitted).toEqual(['token-42', 'second-emit'])

      host.off(auditId)

      // Fast native service unified with host.status() and host.call().
      host.registerService('kv', (method, payload) => {
        if (method !== 'echo') throw new Error(`unknown method ${method}`)
        return enc.encode(`kv:${dec.decode(payload)}`)
      })

      const status = host.status()
      expect(status.services.some(s => s.name === 'kv')).toBe(true)

      // BUFFER_TOO_SMALL check on callServiceInto.
      const tiny = new Uint8Array(2)
      let smallErr: RutisFFIError | undefined
      try {
        host.callServiceInto('kv', 'echo', enc.encode('ping'), tiny)
      } catch (err) {
        smallErr = err as RutisFFIError
      }
      expect(smallErr).toBeInstanceOf(RutisFFIError)
      expect(smallErr!.code).toBe(ERR.BUFFER_TOO_SMALL)
      expect(smallErr!.needed).toBe(7)

      // Fast binary service call.
      const fastLen = host.callServiceInto('kv', 'echo', enc.encode('ping'), out)
      expect(dec.decode(out.subarray(0, fastLen))).toBe('kv:ping')

      // JSON control-plane host.call hits the exact same registered service.
      const rpcResult = host.call<string>('kv', 'echo', ['json-arg'])
      expect(rpcResult).toBe('kv:"json-arg"')

      // Unregister service -> both fast and JSON paths report SERVICE_NOT_FOUND.
      host.unregisterService('kv')

      let notFoundFast: RutisFFIError | undefined
      try {
        host.callServiceInto('kv', 'echo', enc.encode('ping'), out)
      } catch (err) {
        notFoundFast = err as RutisFFIError
      }
      expect(notFoundFast).toBeInstanceOf(RutisFFIError)
      expect(notFoundFast!.code).toBe(ERR.SERVICE_NOT_FOUND)

      let notFoundRpc: RutisFFIError | undefined
      try {
        host.call('kv', 'echo', ['json-arg'])
      } catch (err) {
        notFoundRpc = err as RutisFFIError
      }
      expect(notFoundRpc).toBeInstanceOf(RutisFFIError)
      expect(notFoundRpc!.code).toBe(ERR.SERVICE_NOT_FOUND)

      const stopped = host.shutdown({ deadlineMs: 2000 })
      expect(stopped.clean).toBe(true)
    } finally {
      host.drop()
    }
  })

  test('drop and Symbol.dispose without shutdown terminate spawned runtime processes', () => {
    const pidAlive = (pid: number): boolean => {
      try {
        process.kill(pid, 0)
        return true
      } catch (err) {
        return (err as NodeJS.ErrnoException).code === 'EPERM'
      }
    }

    const tmp = mkdtempSync(join(tmpdir(), 'rutis-bun-drop-reap-'))
    const bunRuntime = resolve(fileURLToPath(new URL('..', import.meta.url)))
    try {
      for (const mode of ['drop', 'dispose'] as const) {
        const host = Host.start({
          config: {
            id: `bun-${mode}-reap`,
            runtimes: {
              bun: { project: tmp, runtime: bunRuntime, program: process.execPath },
            },
          },
        })
        host.waitReady(15000)
        const rt = host.status().runtimes.find(r => r.name === 'bun')
        expect(rt?.pid).toBeDefined()
        const pid = rt!.pid!
        expect(pidAlive(pid)).toBe(true)

        if (mode === 'drop') host.drop()
        else host[Symbol.dispose]()

        expect(pidAlive(pid)).toBe(false)
      }
    } finally {
      rmSync(tmp, { recursive: true, force: true })
    }
  })
})
