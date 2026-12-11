export const RUTIS_ABI_VERSION = 1
export const RUTIS_GLOBAL_HANDLE = 0n
export const TIMEOUT_INFINITE = 0xffff_ffff_ffff_ffffn

export const ERR = {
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
} as const

export interface ErrorEnvelope {
  code: number
  kind: string
  message: string
  retryable: boolean
  details?: unknown
}

export class RutisFFIError extends Error {
  readonly code: number
  readonly kind: string
  readonly retryable: boolean
  readonly details?: unknown
  readonly needed?: number

  constructor(envelope: ErrorEnvelope, needed?: number) {
    super(`[${envelope.code} ${envelope.kind}] ${envelope.message}`)
    this.name = 'RutisFFIError'
    this.code = envelope.code
    this.kind = envelope.kind
    this.retryable = envelope.retryable
    this.details = envelope.details
    if (needed !== undefined) {
      this.needed = needed
    } else if (
      envelope.details &&
      typeof envelope.details === 'object' &&
      'needed' in envelope.details &&
      typeof (envelope.details as { needed?: unknown }).needed === 'number'
    ) {
      this.needed = (envelope.details as { needed: number }).needed
    }
  }
}

export type FastEventHandler = (payload: Uint8Array) => Uint8Array | null | undefined | void
export type FastServiceHandler = (method: string, payload: Uint8Array) => Uint8Array

export interface OpDescriptor {
  name: string
  mode: 'call' | 'stream'
  summary: string
  handle_kind?: string
  request_type: string
  response_type: string
  stream_event_type?: string
}

export interface Manifest {
  abi_version: number
  ops_version: string
  digest: string
  ops: OpDescriptor[]
  schemas: Record<string, unknown>
}

export interface PingResponse {
  abiVersion: number
  opsVersion: string
  manifestDigest: string
}

export interface LocalRuntimeSpec {
  name: string
  anchor?: string | null
  npmDefault?: boolean
}

export interface HostStartRequest {
  config?: unknown
  configPath?: string | null
  localRuntime?: LocalRuntimeSpec | null
  persistEdits?: boolean
  transport?: 'memory' | 'shm'
  shmRingCapacity?: number | null
}

export interface BoundListenerDto {
  name: string
  address: string
}

export interface HostStartResponse {
  host: string
  id: string
  localChannel?: string | null
  listening: BoundListenerDto[]
  warnings: string[]
}

export interface FailureDto {
  id: string
  error: string
}

export interface ReconcileReportDto {
  warnings: string[]
  issues: string[]
  newFailures: FailureDto[]
  failures: FailureDto[]
}

export interface HostReconcileRequest {
  rows?: unknown[] | null
  layers?: Array<{ name: string; patches: unknown[] }> | null
  editableLayer?: string | null
}

export type HostEditRequest =
  | {
      action: 'create'
      name: string
      id?: string | null
      config?: unknown
      group?: boolean
      instanced?: boolean
      disabled?: boolean
      inject?: string[]
      isolate?: Record<string, unknown>
      parent?: string | null
      position?: number | null
    }
  | { action: 'update'; id: string; config: unknown }
  | { action: 'set_disabled'; id: string; disabled: boolean }
  | { action: 'set_inject'; id: string; inject: string[] }
  | { action: 'set_isolate'; id: string; isolate: Record<string, unknown> }
  | { action: 'rename_module'; id: string; name: string }
  | { action: 'move_to'; id: string; parent?: string | null; position?: number | null }
  | { action: 'remove'; id: string; timeout_ms?: number | null }
  | { action: 'reload_row'; id: string; timeout_ms?: number | null }

export interface HostEditResponse {
  id?: string | null
  report?: ReconcileReportDto | null
}

export interface HostReloadResponse {
  rows: number
  stopped: string[]
  warnings: string[]
}

export interface HostStatusDto {
  text: string
  rows: Array<{ id: string; state: string; instance?: string | null; reason?: string | null }>
  services: Array<{ name: string; provider?: string | null }>
  runtimes: Array<{ name: string; state: string; pid?: number | null; reason?: string | null }>
  calls: Array<{ service: string; method: string; elapsedMs: number; from?: string | null; to?: string | null }>
}

export interface EntryDto {
  id: string
  status: string
  options: unknown
  meta: unknown
  parent?: string | null
  error?: string | null
  rejected?: string | null
  schema?: unknown
}

export interface HostDiagnosticsRequest {
  includeObservability?: boolean
  includeSites?: boolean
}

export interface HostDiagnosticsResponse {
  shuttingDown: boolean
  text: string
  pluginCount: number
  bindingCount: number
  backlogCount: number
  rowDependencies: Record<string, string[]>
  observability?: { mode: string; metricsCount: number; samplesCount: number; sitesCount: number } | null
}

export interface CheckReportDto {
  ok: boolean
  rows: Array<{ id: string; name: string; status: string; error?: string | null; warnings: string[] }>
  issues: string[]
}

export interface HostOpenChannelRequest {
  transport?: 'memory' | 'shm'
  shmRingCapacity?: number | null
}

export interface HostShutdownRequest {
  deadlineMs?: number | null
  killProcesses?: boolean
}

export interface HostShutdownResponse {
  clean: boolean
  stillRunning: string[]
  waiting: number
  unfinished?: string | null
}

export type HostWatchEventDto =
  | { kind: 'loader_changed'; detail: unknown }
  | { kind: 'service_changed'; key: string; change: string }
  | { kind: 'fiber_status'; plugin_id: number; from: string; to: string }
  | { kind: 'kernel_error'; message: string }

export type StreamFrame =
  | { type: 'event'; seq: number; data: HostWatchEventDto }
  | { type: 'end'; seq: number; outcome: 'completed' | 'cancelled' | 'errored'; error?: ErrorEnvelope }

export interface RecvBatchOptions {
  timeoutMs?: number
  maxFrames?: number
  maxBytes?: number
}

export interface TryRecvBatchOptions {
  maxFrames?: number
  maxBytes?: number
}

export interface ShmAttachRequest {
  shmFd: number
  sendWakeFd: number
  recvWakeFd: number
}

export function encodeTimeout(timeoutMs?: number): bigint {
  if (timeoutMs === undefined || timeoutMs === null || !Number.isFinite(timeoutMs)) {
    return TIMEOUT_INFINITE
  }
  return BigInt(Math.max(0, Math.trunc(timeoutMs)))
}

export function packBatch(frames: readonly Uint8Array[]): Uint8Array {
  let total = 0
  for (const frame of frames) total += 4 + frame.byteLength
  const out = new Uint8Array(total)
  const view = new DataView(out.buffer, out.byteOffset, out.byteLength)
  let offset = 0
  for (const frame of frames) {
    if (frame.byteLength > 0xffff_ffff) {
      throw new RutisFFIError({
        code: ERR.INVALID_PARAMS,
        kind: 'invalid_params',
        message: `frame length ${frame.byteLength} exceeds u32`,
        retryable: false,
      })
    }
    view.setUint32(offset, frame.byteLength, true)
    offset += 4
    out.set(frame, offset)
    offset += frame.byteLength
  }
  return out
}

export function unpackBatch(packed: Uint8Array): Uint8Array[] {
  const frames: Uint8Array[] = []
  const view = new DataView(packed.buffer, packed.byteOffset, packed.byteLength)
  let offset = 0
  while (offset < packed.byteLength) {
    if (packed.byteLength - offset < 4) {
      throw new RutisFFIError({
        code: ERR.INVALID_PARAMS,
        kind: 'invalid_params',
        message: 'truncated u32 frame header in packed batch',
        retryable: false,
      })
    }
    const len = view.getUint32(offset, true)
    offset += 4
    if (packed.byteLength - offset < len) {
      throw new RutisFFIError({
        code: ERR.INVALID_PARAMS,
        kind: 'invalid_params',
        message: `truncated frame payload in packed batch: expected ${len} bytes, remaining ${packed.byteLength - offset}`,
        retryable: false,
      })
    }
    frames.push(packed.subarray(offset, offset + len))
    offset += len
  }
  return frames
}
