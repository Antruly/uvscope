export type ListenerTransport = 'tcp' | 'udp'
export type InterceptMode = '' | 'https' | 'mysql-tls'
export type CertSource = 'keep' | 'ephemeral' | 'managed' | 'pem'
export type CacheLimitUnit = 'KiB' | 'MiB'

export const CACHE_LIMIT_MIN_BYTES = 64 * 1024
export const CACHE_LIMIT_MAX_BYTES = 512 * 1024 * 1024
export const CACHE_LIMIT_DEFAULT_BYTES = 4 * 1024 * 1024

export interface ListenerInfo {
  id: string
  transport: ListenerTransport
  name?: string
  host: string
  port: number
  autoStart?: boolean
  isolated?: boolean
  pid?: number
  state: 'stopped' | 'starting' | 'listening' | 'stopping' | 'error'
  error?: string
  startedAt?: string
  stoppedAt?: string
  sessionCount?: number
  activeSessions?: number
  datagrams?: number
  lastPeer?: string
  nextSeq?: number
  forwardHost?: string
  forwardPort?: number
  sniff?: boolean
  intercept?: InterceptMode | string
  hasCertKey?: boolean
  cacheLimitBytes?: number
  captureCount?: number
  captureBytes?: number
  trafficNextSeq?: number
  receivedBytes?: number
  sentBytes?: number
}

export interface ManagedCertificate {
  id: string
  name: string
  source?: string
  subject?: string
  issuer?: string
  notAfter?: string
  expired?: boolean
  createdAt?: string
  keyType?: string
  keyBits?: number
}

export interface ListenerFormState {
  transport: ListenerTransport
  name: string
  host: string
  port: number
  autoStart: boolean
  isolated: boolean
  startNow: boolean
  forwardHost: string
  forwardPort: number
  sniff: boolean
  intercept: InterceptMode
  certSource: CertSource
  certId: string
  certPem: string
  keyPem: string
  cacheLimitValue: number
  cacheLimitUnit: CacheLimitUnit
}

export function defaultListenerForm(): ListenerFormState {
  return {
    transport: 'tcp',
    name: '',
    host: '127.0.0.1',
    port: 9000,
    autoStart: false,
    isolated: false,
    startNow: true,
    forwardHost: '',
    forwardPort: 0,
    sniff: false,
    intercept: '',
    certSource: 'ephemeral',
    certId: '',
    certPem: '',
    keyPem: '',
    cacheLimitValue: 4,
    cacheLimitUnit: 'MiB',
  }
}

export function formFromListener(listener: ListenerInfo): ListenerFormState {
  const cache = cacheLimitFromBytes(listener.cacheLimitBytes ?? CACHE_LIMIT_DEFAULT_BYTES)
  const intercept: InterceptMode =
    listener.intercept === 'https' || listener.intercept === 'mysql-tls' ? listener.intercept : ''
  return {
    transport: listener.transport,
    name: listener.name ?? '',
    host: listener.host,
    port: listener.port,
    autoStart: Boolean(listener.autoStart),
    isolated: Boolean(listener.isolated),
    startNow: true,
    forwardHost: listener.forwardHost ?? '',
    forwardPort: listener.forwardPort ?? 0,
    sniff: Boolean(listener.sniff),
    intercept,
    certSource: 'keep',
    certId: '',
    certPem: '',
    keyPem: '',
    cacheLimitValue: cache.value,
    cacheLimitUnit: cache.unit,
  }
}

export function cacheLimitToBytes(value: number, unit: CacheLimitUnit): number {
  const amount = Number.isFinite(value) ? value : 0
  const factor = unit === 'MiB' ? 1024 * 1024 : 1024
  return Math.round(amount * factor)
}

export function cacheLimitFromBytes(bytes: number): { value: number; unit: CacheLimitUnit } {
  const safe = Number.isFinite(bytes) && bytes > 0 ? bytes : CACHE_LIMIT_DEFAULT_BYTES
  if (safe >= 1024 * 1024 && safe % (1024 * 1024) === 0) {
    return { value: safe / (1024 * 1024), unit: 'MiB' }
  }
  if (safe >= 1024 && safe % 1024 === 0) {
    return { value: safe / 1024, unit: 'KiB' }
  }
  return { value: safe / 1024, unit: 'KiB' }
}

export function isForwardingListener(listener?: ListenerInfo | null): boolean {
  return Boolean(listener && listener.forwardHost && (listener.forwardPort ?? 0) > 0)
}

export interface CaptureHeader {
  name: string
  value: string
}

export interface TrafficEvent {
  seq: number
  at: string
  sessionId: string
  direction: 'c2s' | 's2c'
  payload?: import('./binary').BinaryPayload
  [key: string]: unknown
}

export interface CaptureListResponse {
  ok: boolean
  captures?: CaptureRecord[]
  total?: number
  totalBytes?: number
  limitBytes?: number
  categories?: Record<string, number>
  firstSeq?: number
  nextSeq?: number
  error?: string
}

export interface CaptureRecord {
  id: string
  seq: number
  at: string
  sessionId?: string
  category: string
  summary?: string
  bytes?: number
  truncated?: boolean
  // HTTP captures.
  method?: string
  scheme?: string
  host?: string
  url?: string
  path?: string
  status?: number
  requestHeaders?: CaptureHeader[]
  responseHeaders?: CaptureHeader[]
  requestBody?: import('./binary').BinaryPayload
  responseBody?: import('./binary').BinaryPayload
  contentType?: string
  requestBytes?: number
  responseBytes?: number
  startedAt?: string
  durationMs?: number
  // MySQL captures.
  sql?: string
  command?: string
  database?: string
  ok?: boolean
  errorCode?: number
  errorMessage?: string
  affectedRows?: number
  lastInsertId?: number
  warnings?: number
  rowCount?: number
  columnCount?: number
  columns?: string[]
}
