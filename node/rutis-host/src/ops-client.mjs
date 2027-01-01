import { existsSync } from 'node:fs'
import { createRequire } from 'node:module'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'

export const RUTIS_ABI_VERSION = 1
export const RUTIS_GLOBAL_HANDLE = 0n
export const TIMEOUT_INFINITE = 0xffff_ffff_ffff_ffffn

export const ERR = Object.freeze({
  INVALID_OP: 1001,
  INVALID_PARAMS: 1002,
  INVALID_HANDLE: 1003,
  MODE_MISMATCH: 1004,
  ABORTED: 1005,
  CONFIG_INVALID: 2001,
  HOST_START_FAILED: 2002,
  RECONCILE_FAILED: 2003,
  EDIT_FAILED: 2004,
  RELOAD_REFUSED: 2005,
  SHUTDOWN_TIMEOUT: 2006,
  HOST_CLOSED: 2007,
  SERVICE_NOT_FOUND: 3001,
  NO_METHOD: 3002,
  BAD_ARGUMENT: 3003,
  REMOTE_THROWN: 3004,
  REENTRANT_CALL: 3005,
  BUFFER_TOO_SMALL: 3006,
  CHANNEL_CLOSED: 4001,
  CHANNEL_REJECTED: 4002,
  HANDSHAKE_FAILED: 4003,
  SHM_FAILED: 4004,
  RECV_TIMEOUT: 4005,
  INTERNAL_PANIC: 5001,
  INTERNAL_ERROR: 5002,
})

const DEFAULT_MAX_BATCH_FRAMES = 64
const DEFAULT_MAX_BATCH_BYTES = 8 << 20

export class RutisFFIError extends Error {
  constructor(envelope, needed) {
    super(`[${envelope.code} ${envelope.kind}] ${envelope.message}`)
    this.name = 'RutisFFIError'
    this.code = envelope.code
    this.kind = envelope.kind
    this.retryable = Boolean(envelope.retryable)
    this.details = envelope.details
    if (needed !== undefined) {
      this.needed = needed
    } else if (envelope.details && typeof envelope.details === 'object' && typeof envelope.details.needed === 'number') {
      this.needed = envelope.details.needed
    }
  }
}

function wrapNativeError(err) {
  if (err instanceof RutisFFIError) return err
  if (err && typeof err.rutisErrorJson === 'string') {
    try {
      const envelope = JSON.parse(err.rutisErrorJson)
      return new RutisFFIError(envelope, typeof err.needed === 'number' ? err.needed : undefined)
    } catch {}
  }
  if (err && typeof err.code === 'number') {
    return new RutisFFIError({
      code: err.code,
      kind: 'ffi_error',
      message: err.message ?? String(err),
      retryable: false,
    }, typeof err.needed === 'number' ? err.needed : undefined)
  }
  return err
}

export function encodeTimeout(timeoutMs) {
  if (timeoutMs === undefined || timeoutMs === null || !Number.isFinite(timeoutMs)) return TIMEOUT_INFINITE
  return BigInt(Math.max(0, Math.trunc(timeoutMs)))
}

export function packBatch(frames) {
  let total = 0
  for (const frame of frames) total += 4 + frame.byteLength
  const out = new Uint8Array(total)
  const view = new DataView(out.buffer, out.byteOffset, out.byteLength)
  let offset = 0
  for (const frame of frames) {
    if (frame.byteLength > 0xffff_ffff) {
      throw new RutisFFIError({ code: ERR.INVALID_PARAMS, kind: 'invalid_params', message: `frame length ${frame.byteLength} exceeds u32`, retryable: false })
    }
    view.setUint32(offset, frame.byteLength, true)
    offset += 4
    out.set(frame, offset)
    offset += frame.byteLength
  }
  return out
}

export function unpackBatch(packed) {
  const frames = []
  const view = new DataView(packed.buffer, packed.byteOffset, packed.byteLength)
  let offset = 0
  while (offset < packed.byteLength) {
    if (packed.byteLength - offset < 4) {
      throw new RutisFFIError({ code: ERR.INVALID_PARAMS, kind: 'invalid_params', message: 'truncated u32 frame header in packed batch', retryable: false })
    }
    const len = view.getUint32(offset, true)
    offset += 4
    if (packed.byteLength - offset < len) {
      throw new RutisFFIError({ code: ERR.INVALID_PARAMS, kind: 'invalid_params', message: `truncated frame payload in packed batch: expected ${len} bytes, remaining ${packed.byteLength - offset}`, retryable: false })
    }
    frames.push(packed.subarray(offset, offset + len))
    offset += len
  }
  return frames
}

const require = createRequire(import.meta.url)
let defaultBinding

export function resolveAddonPath(explicitPath) {
  if (explicitPath) return explicitPath
  if (process.env.RUTIS_NAPI_ADDON) return process.env.RUTIS_NAPI_ADDON
  const here = dirname(fileURLToPath(import.meta.url))
  const local = resolve(here, '..', 'native', 'rutis_napi.node')
  if (existsSync(local)) return local
  return join(process.cwd(), 'native', 'rutis_napi.node')
}

export function loadNativeBinding(addonPath) {
  if (!addonPath && defaultBinding) return defaultBinding
  const loaded = require(resolveAddonPath(addonPath))
  if (!addonPath) defaultBinding = loaded
  return loaded
}

const handleFinalizer = new FinalizationRegistry(({ binding, handle, isHost }) => {
  if (isHost) {
    try { callJson(binding, handle, 'host.shutdown', { deadlineMs: 5000, killProcesses: true }) } catch {}
  }
  try { binding.drop(handle) } catch {}
})

function invoke(fn) {
  try {
    return fn()
  } catch (err) {
    throw wrapNativeError(err)
  }
}

export function callJson(binding, handle, op, params = {}) {
  const raw = invoke(() => binding.callJson(handle, op, JSON.stringify(params ?? {})))
  return JSON.parse(raw)
}

export function abiVersion(binding = loadNativeBinding()) {
  return binding.abiVersion()
}

export function manifest(binding = loadNativeBinding()) {
  return JSON.parse(binding.manifestJson())
}

export function ping(binding = loadNativeBinding()) {
  return callJson(binding, RUTIS_GLOBAL_HANDLE, 'system.ping', {})
}

export class AbortHandle {
  #dropped = false
  #binding

  constructor(handle, binding = loadNativeBinding()) {
    this.handle = handle
    this.#binding = binding
    handleFinalizer.register(this, { binding, handle }, this)
  }

  static create(binding = loadNativeBinding()) {
    const res = callJson(binding, RUTIS_GLOBAL_HANDLE, 'abort.create', {})
    return new AbortHandle(BigInt(res.abort), binding)
  }

  cancel() {
    if (!this.#dropped) this.#binding.abort(this.handle)
  }

  drop() {
    if (this.#dropped) return
    this.#dropped = true
    handleFinalizer.unregister(this)
    this.#binding.drop(this.handle)
  }

  [Symbol.dispose]() {
    this.drop()
  }
}

export class NativeChannel {
  #dropped = false
  #binding

  constructor(handle, binding = loadNativeBinding()) {
    this.handle = handle
    this.#binding = binding
    handleFinalizer.register(this, { binding, handle }, this)
  }

  static memoryPair(binding = loadNativeBinding()) {
    const res = callJson(binding, RUTIS_GLOBAL_HANDLE, 'channel.memoryPair', {})
    return [new NativeChannel(BigInt(res.left), binding), new NativeChannel(BigInt(res.right), binding)]
  }

  static shmPair(ringCapacity, binding = loadNativeBinding()) {
    const params = ringCapacity !== undefined ? { ringCapacity } : {}
    const res = callJson(binding, RUTIS_GLOBAL_HANDLE, 'channel.shmPair', params)
    return [new NativeChannel(BigInt(res.left), binding), new NativeChannel(BigInt(res.right), binding)]
  }

  send(frame) {
    invoke(() => this.#binding.channelSend(this.handle, frame))
  }

  sendBatch(frames) {
    const packed = frames instanceof Uint8Array ? frames : packBatch(frames)
    return invoke(() => this.#binding.channelSendBatch(this.handle, packed))
  }

  recv(timeoutMs) {
    return invoke(() => this.#binding.channelRecv(this.handle, encodeTimeout(timeoutMs)))
  }

  recvInto(buf, timeoutMs) {
    return invoke(() => this.#binding.channelRecvInto(this.handle, buf, encodeTimeout(timeoutMs)))
  }

  recvBatch(options = {}) {
    const packed = invoke(() => this.#binding.channelRecvBatch(
      this.handle,
      encodeTimeout(options.timeoutMs),
      options.maxFrames ?? DEFAULT_MAX_BATCH_FRAMES,
      options.maxBytes ?? DEFAULT_MAX_BATCH_BYTES,
    ))
    return packed === null ? null : unpackBatch(packed)
  }

  tryRecvBatch(options = {}) {
    const packed = invoke(() => this.#binding.channelTryRecvBatch(
      this.handle,
      options.maxFrames ?? DEFAULT_MAX_BATCH_FRAMES,
      options.maxBytes ?? DEFAULT_MAX_BATCH_BYTES,
    ))
    return packed === null ? null : unpackBatch(packed)
  }

  close(kind = 'done', reason) {
    const params = reason !== undefined ? { kind, reason } : { kind }
    callJson(this.#binding, this.handle, 'channel.close', params)
  }

  drop() {
    if (this.#dropped) return
    this.#dropped = true
    handleFinalizer.unregister(this)
    this.#binding.drop(this.handle)
  }

  [Symbol.dispose]() {
    this.drop()
  }
}

export class Host {
  #dropped = false
  #shutDown = false
  #binding

  constructor(res, binding) {
    this.id = res.id
    this.handle = BigInt(res.host)
    this.localChannel = res.localChannel ? new NativeChannel(BigInt(res.localChannel), binding) : null
    this.listening = res.listening
    this.warnings = res.warnings
    this.#binding = binding
    handleFinalizer.register(this, { binding, handle: this.handle, isHost: true }, this)
  }

  static start(options = {}, binding = loadNativeBinding()) {
    const res = callJson(binding, RUTIS_GLOBAL_HANDLE, 'host.start', options)
    return new Host(res, binding)
  }

  waitReady(timeoutMs) {
    return callJson(this.#binding, this.handle, 'host.waitReady', timeoutMs !== undefined ? { timeoutMs } : {})
  }

  reconcile(req) {
    return callJson(this.#binding, this.handle, 'host.reconcile', req)
  }

  edit(req) {
    return callJson(this.#binding, this.handle, 'host.edit', req)
  }

  reload(config) {
    return callJson(this.#binding, this.handle, 'host.reload', { config })
  }

  status() {
    return callJson(this.#binding, this.handle, 'host.status', {})
  }

  entries(id) {
    return callJson(this.#binding, this.handle, 'host.entries', id !== undefined ? { id } : {}).entries
  }

  diagnostics(req = {}) {
    return callJson(this.#binding, this.handle, 'host.diagnostics', req)
  }

  check(rows) {
    return callJson(this.#binding, this.handle, 'host.check', { rows })
  }

  openChannel(req = {}) {
    const res = callJson(this.#binding, this.handle, 'host.openChannel', req)
    return new NativeChannel(BigInt(res.channel), this.#binding)
  }

  call(service, method, args = []) {
    return callJson(this.#binding, this.handle, 'host.call', { service, method, args }).result
  }

  async *watchFrames(options = {}) {
    const params = {}
    if (options.loader !== undefined) params.loader = options.loader
    if (options.services !== undefined) params.services = options.services
    if (options.fibers !== undefined) params.fibers = options.fibers
    if (options.errors !== undefined) params.errors = options.errors
    if (options.abort) params.__abort = String(options.abort.handle)

    const sliceMs = Math.max(1, Math.trunc(options.pollMs ?? 15))
    const deadline = options.timeoutMs !== undefined ? Date.now() + options.timeoutMs : undefined
    const stream = invoke(() => this.#binding.streamOpen(this.handle, 'host.watch', JSON.stringify(params)))
    try {
      for (;;) {
        const waitMs = deadline !== undefined ? Math.max(1, Math.min(sliceMs, deadline - Date.now())) : sliceMs
        let raw
        try {
          raw = invoke(() => this.#binding.streamNext(stream, encodeTimeout(waitMs)))
        } catch (err) {
          if (err instanceof RutisFFIError && err.code === ERR.RECV_TIMEOUT) {
            if (deadline !== undefined && Date.now() >= deadline) throw err
            await new Promise(resolve => setTimeout(resolve, 0))
            continue
          }
          throw err
        }
        if (raw === null) return
        const frame = JSON.parse(raw)
        yield frame
        if (frame.type === 'end') return
      }
    } finally {
      this.#binding.streamFree(stream)
    }
  }

  async *watch(options = {}) {
    for await (const frame of this.watchFrames(options)) {
      if (frame.type === 'event') {
        yield frame.data
      } else if (frame.outcome === 'errored') {
        throw new RutisFFIError(frame.error ?? {
          code: ERR.INTERNAL_ERROR,
          kind: 'stream_errored',
          message: 'host.watch stream terminated with error',
          retryable: false,
        })
      } else {
        return
      }
    }
  }

  shutdown(req = {}) {
    const res = callJson(this.#binding, this.handle, 'host.shutdown', req)
    if (res.clean || req.killProcesses) this.#shutDown = true
    return res
  }

  onSync(event, listener) {
    return invoke(() => this.#binding.fastOnSync(this.handle, event, listener))
  }

  off(listenerId) {
    invoke(() => this.#binding.fastOff(this.handle, listenerId))
  }

  bailInto(event, payload, outBuf) {
    return invoke(() => this.#binding.fastBailInto(this.handle, event, payload, outBuf))
  }

  emit(event, payload) {
    invoke(() => this.#binding.fastEmit(this.handle, event, payload))
  }

  registerService(service, handler, methods) {
    const args = methods?.length ? [JSON.stringify(methods)] : []
    invoke(() => this.#binding.fastServiceRegister(this.handle, service, handler, ...args))
  }

  unregisterService(service) {
    invoke(() => this.#binding.fastServiceUnregister(this.handle, service))
  }

  callServiceInto(service, method, payload, outBuf) {
    return invoke(() => this.#binding.fastServiceCallInto(this.handle, service, method, payload, outBuf))
  }

  drop() {
    if (this.#dropped) return
    this.#dropped = true
    handleFinalizer.unregister(this)
    if (this.localChannel) {
      try { this.localChannel.close('done') } catch {}
      this.localChannel.drop()
    }
    if (!this.#shutDown) {
      this.#shutDown = true
      try {
        callJson(this.#binding, this.handle, 'host.shutdown', { deadlineMs: 5000, killProcesses: true })
      } catch {}
    }
    this.#binding.drop(this.handle)
  }

  close() {
    this.drop()
  }

  [Symbol.dispose]() {
    this.drop()
  }
}

export function createClient(binding = loadNativeBinding()) {
  return {
    binding,
    abiVersion: () => abiVersion(binding),
    manifest: () => manifest(binding),
    ping: () => ping(binding),
    callJson: (handle, op, params) => callJson(binding, handle, op, params),
    AbortHandle: { create: () => AbortHandle.create(binding) },
    NativeChannel: {
      memoryPair: () => NativeChannel.memoryPair(binding),
      shmPair: ringCapacity => NativeChannel.shmPair(ringCapacity, binding),
    },
    Host: { start: options => Host.start(options, binding) },
  }
}
