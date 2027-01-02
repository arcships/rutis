import { CString, FFIType, JSCallback, cc, dlopen, ptr, toArrayBuffer } from 'bun:ffi'
import { existsSync } from 'node:fs'
import { dirname, join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import {
  ERR,
  RutisFFIError,
  encodeTimeout,
  unpackBatch,
  type ErrorEnvelope,
  type FastEventHandler,
  type FastServiceHandler,
} from './host-types.ts'

export {
  ERR,
  RUTIS_ABI_VERSION,
  RUTIS_GLOBAL_HANDLE,
  RutisFFIError,
  encodeTimeout,
  packBatch,
  unpackBatch,
  type ErrorEnvelope,
  type FastEventHandler,
  type FastServiceHandler,
} from './host-types.ts'

const textEncoder = new TextEncoder()
const textDecoder = new TextDecoder()
const cstr = (value: string): Uint8Array => textEncoder.encode(`${value}\0`)
const bufPtr = (buf: Uint8Array): number | null => (buf.byteLength === 0 ? null : ptr(buf))

function libraryFilename(): string {
  if (process.platform === 'darwin') return 'librutis_ffi.dylib'
  if (process.platform === 'win32') return 'rutis_ffi.dll'
  return 'librutis_ffi.so'
}

export function resolveLibraryPath(explicitPath?: string): string {
  if (explicitPath) return explicitPath
  if (process.env.RUTIS_FFI_LIB) return process.env.RUTIS_FFI_LIB

  const name = libraryFilename()
  if (process.env.CARGO_TARGET_DIR) {
    for (const profile of ['release', 'debug']) {
      const candidate = join(process.env.CARGO_TARGET_DIR, profile, name)
      if (existsSync(candidate)) return candidate
    }
  }
  const here = dirname(fileURLToPath(import.meta.url))
  const bases = [resolve(here, '..', '..', '..'), resolve(here, '..', '..'), process.cwd()]
  for (const base of bases) {
    for (const profile of ['release', 'debug']) {
      const candidate = join(base, 'target', profile, name)
      if (existsSync(candidate)) return candidate
    }
  }
  return name
}

const FFI_SYMBOLS = {
  rutis_abi_version: { args: [], returns: FFIType.u32 },
  rutis_manifest_json: { args: [], returns: FFIType.ptr },
  rutis_call: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.ptr },
  rutis_stream_open: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.ptr },
  rutis_stream_next: { args: [FFIType.ptr, FFIType.u64, FFIType.ptr], returns: FFIType.ptr },
  rutis_stream_free: { args: [FFIType.ptr], returns: FFIType.void },
  rutis_channel_send: { args: [FFIType.u64, FFIType.ptr, FFIType.usize, FFIType.ptr], returns: FFIType.i32 },
  rutis_channel_send_batch: { args: [FFIType.u64, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_channel_recv: { args: [FFIType.u64, FFIType.u64, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_channel_recv_into: { args: [FFIType.u64, FFIType.u64, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_channel_recv_batch: { args: [FFIType.u64, FFIType.u64, FFIType.usize, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_channel_try_recv_batch: { args: [FFIType.u64, FFIType.usize, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_on_sync: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.u64 },
  rutis_fast_off: { args: [FFIType.u64, FFIType.u64, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_bail_into: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_emit: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.usize, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_service_register_methods: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_service_register: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_service_unregister: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_fast_service_call_into: { args: [FFIType.u64, FFIType.ptr, FFIType.ptr, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32 },
  rutis_abort: { args: [FFIType.u64], returns: FFIType.void },
  rutis_drop: { args: [FFIType.u64], returns: FFIType.void },
  rutis_bytes_alloc_into: { args: [FFIType.usize, FFIType.ptr], returns: FFIType.void },
  rutis_bytes_free_ptr: { args: [FFIType.ptr], returns: FFIType.void },
  rutis_free_string: { args: [FFIType.ptr], returns: FFIType.void },
  rutis_error_code: { args: [FFIType.ptr], returns: FFIType.u32 },
  rutis_error_message: { args: [FFIType.ptr], returns: FFIType.ptr },
  rutis_error_json: { args: [FFIType.ptr], returns: FFIType.ptr },
  rutis_error_free: { args: [FFIType.ptr], returns: FFIType.void },
} as const

export class RutisFFI {
  readonly libraryPath: string
  private readonly lib
  private readonly shim
  private readonly allocPtr: number
  private readonly freePtr: number
  private readonly eventTrampolinePtr: number
  private readonly serviceTrampolinePtr: number
  private readonly syncEventCb: JSCallback
  private readonly asyncEventCb: JSCallback
  private readonly syncServiceCb: JSCallback
  private nextToken = 1
  private readonly eventHandlers = new Map<number, FastEventHandler>()
  private readonly serviceHandlers = new Map<number, FastServiceHandler>()

  constructor(libraryPath?: string) {
    this.libraryPath = resolveLibraryPath(libraryPath)
    this.lib = dlopen(this.libraryPath, FFI_SYMBOLS)
    this.allocPtr = (this.lib.symbols.rutis_bytes_alloc_into as unknown as { ptr: number }).ptr
    this.freePtr = (this.lib.symbols.rutis_bytes_free_ptr as unknown as { ptr: number }).ptr

    const shimSymbols = {
        rutis_bun_shim_init: { args: [FFIType.ptr, FFIType.ptr, FFIType.ptr], returns: FFIType.void },
        rutis_bun_bytes_alloc_copy: { args: [FFIType.ptr, FFIType.ptr, FFIType.usize, FFIType.ptr], returns: FFIType.void },
        rutis_bun_bytes_free: { args: [FFIType.ptr, FFIType.ptr], returns: FFIType.void },
        rutis_bun_free_mem: { args: [FFIType.ptr], returns: FFIType.void },
        rutis_bun_event_trampoline_ptr: { args: [], returns: FFIType.ptr },
        rutis_bun_service_trampoline_ptr: { args: [], returns: FFIType.ptr },
    } as const
    // Bun's Windows C compiler may have no development headers installed.
    // The packaged shim also keeps the OS thread check in native code.
    const nativeShim = join(dirname(this.libraryPath), 'rutis_bun_ffi.dll')
    this.shim = process.platform === 'win32' && existsSync(nativeShim)
      ? dlopen(nativeShim, shimSymbols)
      : cc({ source: fileURLToPath(new URL('./ffi_shim.c', import.meta.url)), symbols: shimSymbols })

    this.syncEventCb = new JSCallback(
      (payloadPtr: number, payloadLen: bigint, tokenPtr: number, outBytesPtr: number) => {
        const handler = this.eventHandlers.get(Number(tokenPtr))
        if (!handler) return 1
        try {
          const n = Number(payloadLen)
          const input = n > 0 && payloadPtr ? new Uint8Array(toArrayBuffer(payloadPtr, 0, n)).slice() : new Uint8Array(0)
          const reply = handler(input)
          if (reply === null || reply === undefined) return 1
          this.shim.symbols.rutis_bun_bytes_alloc_copy(this.allocPtr, bufPtr(reply), reply.byteLength, outBytesPtr)
          return 0
        } catch {
          return -1
        }
      },
      { args: [FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32, threadsafe: false },
    )

    this.asyncEventCb = new JSCallback(
      (copiedPtr: number, payloadLen: bigint, tokenPtr: number) => {
        let input: Uint8Array
        try {
          const n = Number(payloadLen)
          input = n > 0 && copiedPtr ? new Uint8Array(toArrayBuffer(copiedPtr, 0, n)).slice() : new Uint8Array(0)
        } finally {
          if (copiedPtr) this.shim.symbols.rutis_bun_free_mem(copiedPtr)
        }
        const handler = this.eventHandlers.get(Number(tokenPtr))
        if (!handler) return
        try {
          handler(input)
        } catch {}
      },
      { args: [FFIType.ptr, FFIType.usize, FFIType.ptr], returns: FFIType.void, threadsafe: true },
    )

    this.syncServiceCb = new JSCallback(
      (methodPtr: number, methodLen: bigint, payloadPtr: number, payloadLen: bigint, tokenPtr: number, outBytesPtr: number) => {
        const handler = this.serviceHandlers.get(Number(tokenPtr))
        if (!handler) return -1
        try {
          const mLen = Number(methodLen)
          const method = mLen > 0 && methodPtr ? textDecoder.decode(new Uint8Array(toArrayBuffer(methodPtr, 0, mLen))) : ''
          const pLen = Number(payloadLen)
          const input = pLen > 0 && payloadPtr ? new Uint8Array(toArrayBuffer(payloadPtr, 0, pLen)).slice() : new Uint8Array(0)
          const reply = handler(method, input)
          this.shim.symbols.rutis_bun_bytes_alloc_copy(this.allocPtr, bufPtr(reply), reply.byteLength, outBytesPtr)
          return 0
        } catch {
          return -1
        }
      },
      { args: [FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.usize, FFIType.ptr, FFIType.ptr], returns: FFIType.i32, threadsafe: false },
    )

    this.shim.symbols.rutis_bun_shim_init(this.syncEventCb.ptr, this.asyncEventCb.ptr, this.syncServiceCb.ptr)
    this.eventTrampolinePtr = this.shim.symbols.rutis_bun_event_trampoline_ptr() as number
    this.serviceTrampolinePtr = this.shim.symbols.rutis_bun_service_trampoline_ptr() as number
  }

  private takeError(errSlot: BigUint64Array, needed?: number): RutisFFIError {
    const raw = Number(errSlot[0])
    if (!raw) {
      return new RutisFFIError({ code: ERR.INTERNAL_ERROR, kind: 'internal_error', message: 'FFI call failed without error envelope', retryable: false }, needed)
    }
    try {
      const jsonPtr = this.lib.symbols.rutis_error_json(raw)
      if (jsonPtr) return new RutisFFIError(JSON.parse(new CString(jsonPtr).toString()) as ErrorEnvelope, needed)
      const code = this.lib.symbols.rutis_error_code(raw)
      const msgPtr = this.lib.symbols.rutis_error_message(raw)
      return new RutisFFIError({ code, kind: 'ffi_error', message: msgPtr ? new CString(msgPtr).toString() : 'FFI error', retryable: false }, needed)
    } finally {
      this.lib.symbols.rutis_error_free(raw)
    }
  }

  private takeString(rawPtr: number | null): string {
    if (!rawPtr) return ''
    try {
      return new CString(rawPtr).toString()
    } finally {
      this.lib.symbols.rutis_free_string(rawPtr)
    }
  }

  private takeBytes(bytesSlot: BigUint64Array): Uint8Array {
    try {
      const dataPtr = Number(bytesSlot[0])
      const len = Number(bytesSlot[1])
      if (len === 0 || !dataPtr) return new Uint8Array(0)
      return new Uint8Array(toArrayBuffer(dataPtr, 0, len)).slice()
    } finally {
      this.shim.symbols.rutis_bun_bytes_free(this.freePtr, ptr(bytesSlot))
      bytesSlot[0] = 0n; bytesSlot[1] = 0n; bytesSlot[2] = 0n
    }
  }

  abiVersion(): number {
    return this.lib.symbols.rutis_abi_version()
  }

  manifestJson(): string {
    return this.takeString(this.lib.symbols.rutis_manifest_json() as number | null)
  }

  callJson<T = unknown>(handle: bigint, op: string, params: unknown = {}): T {
    const opBuf = cstr(op)
    const paramsBuf = cstr(JSON.stringify(params ?? {}))
    const errSlot = new BigUint64Array(1)
    const raw = this.lib.symbols.rutis_call(handle, ptr(opBuf), ptr(paramsBuf), ptr(errSlot)) as number | null
    if (!raw || errSlot[0] !== 0n) {
      if (raw) this.lib.symbols.rutis_free_string(raw)
      throw this.takeError(errSlot)
    }
    return JSON.parse(this.takeString(raw)) as T
  }

  streamOpen(handle: bigint, op: string, params: unknown = {}): number {
    const opBuf = cstr(op)
    const paramsBuf = cstr(JSON.stringify(params ?? {}))
    const errSlot = new BigUint64Array(1)
    const streamPtr = this.lib.symbols.rutis_stream_open(handle, ptr(opBuf), ptr(paramsBuf), ptr(errSlot)) as number | null
    if (!streamPtr || errSlot[0] !== 0n) {
      if (streamPtr) this.lib.symbols.rutis_stream_free(streamPtr)
      throw this.takeError(errSlot)
    }
    return streamPtr
  }

  streamNext(streamPtr: number, timeoutMs?: number): string | null {
    const errSlot = new BigUint64Array(1)
    const raw = this.lib.symbols.rutis_stream_next(streamPtr, encodeTimeout(timeoutMs), ptr(errSlot)) as number | null
    if (errSlot[0] !== 0n) {
      if (raw) this.lib.symbols.rutis_free_string(raw)
      throw this.takeError(errSlot)
    }
    return raw ? this.takeString(raw) : null
  }

  streamFree(streamPtr: number): void {
    if (streamPtr) this.lib.symbols.rutis_stream_free(streamPtr)
  }

  channelSend(channel: bigint, frame: Uint8Array): void {
    const errSlot = new BigUint64Array(1)
    if (this.lib.symbols.rutis_channel_send(channel, bufPtr(frame), frame.byteLength, ptr(errSlot)) !== 0) {
      throw this.takeError(errSlot)
    }
  }

  channelSendBatch(channel: bigint, packed: Uint8Array): number {
    const outCount = new BigUint64Array(1)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_channel_send_batch(channel, bufPtr(packed), packed.byteLength, ptr(outCount), ptr(errSlot))
    if (rc !== 0) throw this.takeError(errSlot)
    return Number(outCount[0])
  }

  channelRecv(channel: bigint, timeoutMs?: number): Uint8Array | null {
    const bytesSlot = new BigUint64Array(3)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_channel_recv(channel, encodeTimeout(timeoutMs), ptr(bytesSlot), ptr(errSlot))
    if (rc === 1) return null
    if (rc !== 0) throw this.takeError(errSlot)
    return this.takeBytes(bytesSlot)
  }

  channelRecvInto(channel: bigint, buf: Uint8Array, timeoutMs?: number): number | null {
    const outLen = new BigUint64Array(1)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_channel_recv_into(channel, encodeTimeout(timeoutMs), bufPtr(buf), buf.byteLength, ptr(outLen), ptr(errSlot))
    if (rc === 1) return null
    if (rc !== 0) throw this.takeError(errSlot, Number(outLen[0]))
    return Number(outLen[0])
  }

  channelRecvBatch(channel: bigint, timeoutMs: number | undefined, maxFrames: number, maxBytes: number): Uint8Array[] | null {
    const bytesSlot = new BigUint64Array(3)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_channel_recv_batch(channel, encodeTimeout(timeoutMs), maxFrames, maxBytes, ptr(bytesSlot), ptr(errSlot))
    if (rc === 1) return null
    if (rc !== 0) throw this.takeError(errSlot)
    return unpackBatch(this.takeBytes(bytesSlot))
  }

  channelTryRecvBatch(channel: bigint, maxFrames: number, maxBytes: number): Uint8Array[] | null {
    const bytesSlot = new BigUint64Array(3)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_channel_try_recv_batch(channel, maxFrames, maxBytes, ptr(bytesSlot), ptr(errSlot))
    if (rc === 1) return null
    if (rc !== 0) throw this.takeError(errSlot)
    return unpackBatch(this.takeBytes(bytesSlot))
  }

  fastOnSync(host: bigint, event: string, handler: FastEventHandler): { listenerId: bigint; token: number } {
    const token = this.nextToken++
    this.eventHandlers.set(token, handler)
    const evBuf = cstr(event)
    const errSlot = new BigUint64Array(1)
    const listenerId = this.lib.symbols.rutis_fast_on_sync(host, ptr(evBuf), this.eventTrampolinePtr, token, ptr(errSlot)) as bigint
    if (listenerId === 0n) {
      this.eventHandlers.delete(token)
      throw this.takeError(errSlot)
    }
    return { listenerId, token }
  }

  fastOff(host: bigint, listenerId: bigint, token?: number): void {
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_fast_off(host, listenerId, ptr(errSlot))
    if (token !== undefined) this.eventHandlers.delete(token)
    if (rc !== 0) throw this.takeError(errSlot)
  }

  fastBailInto(host: bigint, event: string, payload: Uint8Array, outBuf: Uint8Array): number | null {
    const evBuf = cstr(event)
    const outLen = new BigUint64Array(1)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_fast_bail_into(host, ptr(evBuf), bufPtr(payload), payload.byteLength, bufPtr(outBuf), outBuf.byteLength, ptr(outLen), ptr(errSlot))
    if (rc === 1) return null
    if (rc !== 0) throw this.takeError(errSlot, Number(outLen[0]))
    return Number(outLen[0])
  }

  fastEmit(host: bigint, event: string, payload: Uint8Array): void {
    const evBuf = cstr(event)
    const errSlot = new BigUint64Array(1)
    if (this.lib.symbols.rutis_fast_emit(host, ptr(evBuf), bufPtr(payload), payload.byteLength, ptr(errSlot)) !== 0) {
      throw this.takeError(errSlot)
    }
  }

  fastServiceRegister(host: bigint, service: string, handler: FastServiceHandler, methods?: readonly string[]): number {
    const token = this.nextToken++
    this.serviceHandlers.set(token, handler)
    const svcBuf = cstr(service)
    const errSlot = new BigUint64Array(1)
    const methodNames = methods?.length ? cstr(JSON.stringify(methods)) : null
    const rc = methodNames
      ? this.lib.symbols.rutis_fast_service_register_methods(host, ptr(svcBuf), ptr(methodNames), this.serviceTrampolinePtr, token, ptr(errSlot))
      : this.lib.symbols.rutis_fast_service_register(host, ptr(svcBuf), this.serviceTrampolinePtr, token, ptr(errSlot))
    if (rc !== 0) {
      this.serviceHandlers.delete(token)
      throw this.takeError(errSlot)
    }
    return token
  }

  fastServiceUnregister(host: bigint, service: string, token?: number): void {
    const svcBuf = cstr(service)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_fast_service_unregister(host, ptr(svcBuf), ptr(errSlot))
    if (token !== undefined) this.serviceHandlers.delete(token)
    if (rc !== 0) throw this.takeError(errSlot)
  }

  fastServiceCallInto(host: bigint, service: string, method: string, payload: Uint8Array, outBuf: Uint8Array): number {
    const svcBuf = cstr(service)
    const mthBuf = cstr(method)
    const outLen = new BigUint64Array(1)
    const errSlot = new BigUint64Array(1)
    const rc = this.lib.symbols.rutis_fast_service_call_into(
      host, ptr(svcBuf), ptr(mthBuf), bufPtr(payload), payload.byteLength, bufPtr(outBuf), outBuf.byteLength, ptr(outLen), ptr(errSlot),
    )
    if (rc !== 0) throw this.takeError(errSlot, Number(outLen[0]))
    return Number(outLen[0])
  }

  releaseEventToken(token: number): void {
    this.eventHandlers.delete(token)
  }

  releaseServiceToken(token: number): void {
    this.serviceHandlers.delete(token)
  }

  abort(abortHandle: bigint): void {
    this.lib.symbols.rutis_abort(abortHandle)
  }

  drop(handle: bigint): void {
    if (handle !== 0n) this.lib.symbols.rutis_drop(handle)
  }
}

let defaultInstance: RutisFFI | undefined

export function getFFI(libraryPath?: string): RutisFFI {
  if (libraryPath) return new RutisFFI(libraryPath)
  defaultInstance ??= new RutisFFI()
  return defaultInstance
}
