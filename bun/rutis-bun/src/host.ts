import {
  ERR,
  RUTIS_GLOBAL_HANDLE,
  RutisFFI,
  RutisFFIError,
  getFFI,
  packBatch,
  type FastEventHandler,
  type FastServiceHandler,
} from './ffi.ts'
import type {
  BoundListenerDto,
  CheckReportDto,
  EntryDto,
  HostDiagnosticsRequest,
  HostDiagnosticsResponse,
  HostEditRequest,
  HostEditResponse,
  HostOpenChannelRequest,
  HostReconcileRequest,
  HostReloadResponse,
  HostShutdownRequest,
  HostShutdownResponse,
  HostStartRequest,
  HostStartResponse,
  HostStatusDto,
  HostWatchEventDto,
  Manifest,
  PingResponse,
  ReconcileReportDto,
  RecvBatchOptions,
  ShmAttachRequest,
  StreamFrame,
  TryRecvBatchOptions,
} from './host-types.ts'

export {
  ERR,
  RUTIS_ABI_VERSION,
  RUTIS_GLOBAL_HANDLE,
  RutisFFI,
  RutisFFIError,
  getFFI,
  packBatch,
  resolveLibraryPath,
  unpackBatch,
} from './ffi.ts'
export type * from './host-types.ts'

export interface HostWatchOptions {
  loader?: boolean
  services?: boolean
  fibers?: boolean
  errors?: boolean
  abort?: AbortHandle
  pollMs?: number
  timeoutMs?: number
}

const DEFAULT_MAX_BATCH_FRAMES = 64
const DEFAULT_MAX_BATCH_BYTES = 8 << 20

const handleFinalizer = new FinalizationRegistry<{ ffi: RutisFFI; handle: bigint; isHost?: boolean }>(({ ffi, handle, isHost }) => {
  if (isHost) {
    try { ffi.callJson(handle, 'host.shutdown', { deadlineMs: 5000, killProcesses: true }) } catch {}
  }
  ffi.drop(handle)
})

export function abiVersion(ffi: RutisFFI = getFFI()): number {
  return ffi.abiVersion()
}

export function manifest(ffi: RutisFFI = getFFI()): Manifest {
  return JSON.parse(ffi.manifestJson()) as Manifest
}

export function ping(ffi: RutisFFI = getFFI()): PingResponse {
  return ffi.callJson<PingResponse>(RUTIS_GLOBAL_HANDLE, 'system.ping', {})
}

export class AbortHandle {
  private dropped = false

  constructor(readonly handle: bigint, private readonly ffi: RutisFFI = getFFI()) {
    handleFinalizer.register(this, { ffi, handle }, this)
  }

  static create(ffi: RutisFFI = getFFI()): AbortHandle {
    const res = ffi.callJson<{ abort: string }>(RUTIS_GLOBAL_HANDLE, 'abort.create', {})
    return new AbortHandle(BigInt(res.abort), ffi)
  }

  cancel(): void {
    if (!this.dropped) this.ffi.abort(this.handle)
  }

  drop(): void {
    if (this.dropped) return
    this.dropped = true
    handleFinalizer.unregister(this)
    this.ffi.drop(this.handle)
  }

  [Symbol.dispose](): void {
    this.drop()
  }
}

export class NativeChannel {
  private dropped = false

  constructor(readonly handle: bigint, private readonly ffi: RutisFFI = getFFI()) {
    handleFinalizer.register(this, { ffi, handle }, this)
  }

  static memoryPair(ffi: RutisFFI = getFFI()): [NativeChannel, NativeChannel] {
    const res = ffi.callJson<{ left: string; right: string }>(RUTIS_GLOBAL_HANDLE, 'channel.memoryPair', {})
    return [new NativeChannel(BigInt(res.left), ffi), new NativeChannel(BigInt(res.right), ffi)]
  }

  static shmPair(ringCapacity?: number, ffi: RutisFFI = getFFI()): [NativeChannel, NativeChannel] {
    const params = ringCapacity !== undefined ? { ringCapacity } : {}
    const res = ffi.callJson<{ left: string; right: string }>(RUTIS_GLOBAL_HANDLE, 'channel.shmPair', params)
    return [new NativeChannel(BigInt(res.left), ffi), new NativeChannel(BigInt(res.right), ffi)]
  }

  static shmCreate(
    ringCapacity?: number,
    ffi: RutisFFI = getFFI(),
  ): { hostChannel: NativeChannel; shmFd: number; peerSendWakeFd: number; peerRecvWakeFd: number } {
    const params = ringCapacity !== undefined ? { ringCapacity } : {}
    const res = ffi.callJson<{
      hostChannel: string
      shmFd: number
      peerSendWakeFd: number
      peerRecvWakeFd: number
    }>(RUTIS_GLOBAL_HANDLE, 'channel.shmCreate', params)
    return {
      hostChannel: new NativeChannel(BigInt(res.hostChannel), ffi),
      shmFd: res.shmFd,
      peerSendWakeFd: res.peerSendWakeFd,
      peerRecvWakeFd: res.peerRecvWakeFd,
    }
  }

  static shmAttach(req: ShmAttachRequest, ffi: RutisFFI = getFFI()): NativeChannel {
    const res = ffi.callJson<{ channel: string }>(RUTIS_GLOBAL_HANDLE, 'channel.shmAttach', req)
    return new NativeChannel(BigInt(res.channel), ffi)
  }

  send(frame: Uint8Array): void {
    this.ffi.channelSend(this.handle, frame)
  }

  sendBatch(frames: readonly Uint8Array[] | Uint8Array): number {
    const packed = frames instanceof Uint8Array ? frames : packBatch(frames)
    return this.ffi.channelSendBatch(this.handle, packed)
  }

  recv(timeoutMs?: number): Uint8Array | null {
    return this.ffi.channelRecv(this.handle, timeoutMs)
  }

  recvInto(buf: Uint8Array, timeoutMs?: number): number | null {
    return this.ffi.channelRecvInto(this.handle, buf, timeoutMs)
  }

  recvBatch(options: RecvBatchOptions = {}): Uint8Array[] | null {
    return this.ffi.channelRecvBatch(
      this.handle,
      options.timeoutMs,
      options.maxFrames ?? DEFAULT_MAX_BATCH_FRAMES,
      options.maxBytes ?? DEFAULT_MAX_BATCH_BYTES,
    )
  }

  tryRecvBatch(options: TryRecvBatchOptions = {}): Uint8Array[] | null {
    return this.ffi.channelTryRecvBatch(
      this.handle,
      options.maxFrames ?? DEFAULT_MAX_BATCH_FRAMES,
      options.maxBytes ?? DEFAULT_MAX_BATCH_BYTES,
    )
  }

  close(kind: 'done' | 'replaced' | 'rejected' = 'done', reason?: string): void {
    const params: { kind: string; reason?: string } = { kind }
    if (reason !== undefined) params.reason = reason
    this.ffi.callJson(this.handle, 'channel.close', params)
  }

  drop(): void {
    if (this.dropped) return
    this.dropped = true
    handleFinalizer.unregister(this)
    this.ffi.drop(this.handle)
  }

  [Symbol.dispose](): void {
    this.drop()
  }
}

export class Host {
  readonly id: string
  readonly handle: bigint
  readonly localChannel: NativeChannel | null
  readonly listening: BoundListenerDto[]
  readonly warnings: string[]
  private dropped = false
  private shutDown = false
  private readonly listenerTokens = new Map<bigint, number>()
  private readonly serviceTokens = new Map<string, number>()

  private constructor(res: HostStartResponse, private readonly ffi: RutisFFI) {
    this.id = res.id
    this.handle = BigInt(res.host)
    this.localChannel = res.localChannel ? new NativeChannel(BigInt(res.localChannel), ffi) : null
    this.listening = res.listening
    this.warnings = res.warnings
    handleFinalizer.register(this, { ffi, handle: this.handle, isHost: true }, this)
  }

  static start(options: HostStartRequest = {}, ffi: RutisFFI = getFFI()): Host {
    const res = ffi.callJson<HostStartResponse>(RUTIS_GLOBAL_HANDLE, 'host.start', options)
    return new Host(res, ffi)
  }

  waitReady(timeoutMs?: number): { ready: boolean } {
    return this.ffi.callJson(this.handle, 'host.waitReady', timeoutMs !== undefined ? { timeoutMs } : {})
  }

  reconcile(req: HostReconcileRequest): ReconcileReportDto {
    return this.ffi.callJson(this.handle, 'host.reconcile', req)
  }

  edit(req: HostEditRequest): HostEditResponse {
    return this.ffi.callJson(this.handle, 'host.edit', req)
  }

  reload(config: unknown): HostReloadResponse {
    return this.ffi.callJson(this.handle, 'host.reload', { config })
  }

  status(): HostStatusDto {
    return this.ffi.callJson(this.handle, 'host.status', {})
  }

  entries(id?: string): EntryDto[] {
    return this.ffi.callJson<{ entries: EntryDto[] }>(this.handle, 'host.entries', id !== undefined ? { id } : {}).entries
  }

  diagnostics(req: HostDiagnosticsRequest = {}): HostDiagnosticsResponse {
    return this.ffi.callJson(this.handle, 'host.diagnostics', req)
  }

  check(rows: unknown[]): CheckReportDto {
    return this.ffi.callJson(this.handle, 'host.check', { rows })
  }

  openChannel(req: HostOpenChannelRequest = {}): NativeChannel {
    const res = this.ffi.callJson<{ channel: string }>(this.handle, 'host.openChannel', req)
    return new NativeChannel(BigInt(res.channel), this.ffi)
  }

  call<T = unknown>(service: string, method: string, args: unknown[] = []): T {
    return this.ffi.callJson<{ result: T }>(this.handle, 'host.call', { service, method, args }).result
  }

  async *watchFrames(options: HostWatchOptions = {}): AsyncGenerator<StreamFrame, void, void> {
    const params: Record<string, unknown> = {}
    if (options.loader !== undefined) params.loader = options.loader
    if (options.services !== undefined) params.services = options.services
    if (options.fibers !== undefined) params.fibers = options.fibers
    if (options.errors !== undefined) params.errors = options.errors
    if (options.abort) params.__abort = String(options.abort.handle)

    const sliceMs = Math.max(1, Math.trunc(options.pollMs ?? 15))
    const deadline = options.timeoutMs !== undefined ? Date.now() + options.timeoutMs : undefined
    const stream = this.ffi.streamOpen(this.handle, 'host.watch', params)
    try {
      for (;;) {
        const waitMs = deadline !== undefined ? Math.max(1, Math.min(sliceMs, deadline - Date.now())) : sliceMs
        let raw: string | null
        try {
          raw = this.ffi.streamNext(stream, waitMs)
        } catch (err) {
          if (err instanceof RutisFFIError && err.code === ERR.RECV_TIMEOUT) {
            if (deadline !== undefined && Date.now() >= deadline) throw err
            await new Promise<void>(resolve => setTimeout(resolve, 0))
            continue
          }
          throw err
        }
        if (raw === null) return
        const frame = JSON.parse(raw) as StreamFrame
        yield frame
        if (frame.type === 'end') return
      }
    } finally {
      this.ffi.streamFree(stream)
    }
  }

  async *watch(options: HostWatchOptions = {}): AsyncGenerator<HostWatchEventDto, void, void> {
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

  shutdown(req: HostShutdownRequest = {}): HostShutdownResponse {
    const res = this.ffi.callJson<HostShutdownResponse>(this.handle, 'host.shutdown', req)
    if (res.clean || req.killProcesses) this.shutDown = true
    return res
  }

  onSync(event: string, listener: FastEventHandler): bigint {
    const { listenerId, token } = this.ffi.fastOnSync(this.handle, event, listener)
    this.listenerTokens.set(listenerId, token)
    return listenerId
  }

  off(listenerId: bigint): void {
    const token = this.listenerTokens.get(listenerId)
    this.listenerTokens.delete(listenerId)
    this.ffi.fastOff(this.handle, listenerId, token)
  }

  bailInto(event: string, payload: Uint8Array, outBuf: Uint8Array): number | null {
    return this.ffi.fastBailInto(this.handle, event, payload, outBuf)
  }

  emit(event: string, payload: Uint8Array): void {
    this.ffi.fastEmit(this.handle, event, payload)
  }

  registerService(service: string, handler: FastServiceHandler, methods?: readonly string[]): void {
    const prev = this.serviceTokens.get(service)
    const token = this.ffi.fastServiceRegister(this.handle, service, handler, methods)
    this.serviceTokens.set(service, token)
    if (prev !== undefined) this.ffi.releaseServiceToken(prev)
  }

  unregisterService(service: string): void {
    const token = this.serviceTokens.get(service)
    this.serviceTokens.delete(service)
    this.ffi.fastServiceUnregister(this.handle, service, token)
  }

  callServiceInto(service: string, method: string, payload: Uint8Array, outBuf: Uint8Array): number {
    return this.ffi.fastServiceCallInto(this.handle, service, method, payload, outBuf)
  }

  drop(): void {
    if (this.dropped) return
    this.dropped = true
    handleFinalizer.unregister(this)
    if (this.localChannel) {
      try { this.localChannel.close('done') } catch {}
      this.localChannel.drop()
    }
    if (!this.shutDown) {
      this.shutDown = true
      try {
        this.ffi.callJson(this.handle, 'host.shutdown', { deadlineMs: 5000, killProcesses: true })
      } catch {}
    }
    this.ffi.drop(this.handle)
    for (const token of this.listenerTokens.values()) this.ffi.releaseEventToken(token)
    this.listenerTokens.clear()
    for (const token of this.serviceTokens.values()) this.ffi.releaseServiceToken(token)
    this.serviceTokens.clear()
  }

  close(): void {
    this.drop()
  }

  [Symbol.dispose](): void {
    this.drop()
  }
}
