import { payloadAscii, payloadHex, payloadLength, type BinaryPayload } from './binary'
import type { TrafficEvent } from './listeners'

export type TrafficExportFormat = 'ascii' | 'hex'
export type TrafficExportScope = 'all' | 'screen'

export interface TrafficExportOptions {
  listenerId: string
  listenerName?: string
  scope: TrafficExportScope
  format: TrafficExportFormat
  exportedAt?: Date | string
}

function pad2(value: number): string {
  return String(value).padStart(2, '0')
}

function exportedAtIso(value?: Date | string): string {
  if (value instanceof Date) return value.toISOString()
  if (typeof value === 'string' && value) return value
  return new Date().toISOString()
}

export function trafficPayloadText(
  payload: BinaryPayload | null | undefined,
  format: TrafficExportFormat,
): string {
  return format === 'hex' ? payloadHex(payload) : payloadAscii(payload)
}

function trafficEventBytes(payload?: BinaryPayload | null): number {
  if (!payload) return 0
  if (typeof payload.length === 'number') return payload.length
  return payloadLength(payload)
}

export function formatTrafficEvent(event: TrafficEvent, format: TrafficExportFormat): string {
  const payload = event?.payload
  const seq = event?.seq ?? ''
  const at = event?.at ?? ''
  const direction = event?.direction ?? ''
  const sessionId = event?.sessionId ?? ''
  const bytes = trafficEventBytes(payload)
  const truncated = Boolean(payload?.truncated)
  const body = trafficPayloadText(payload, format)
  return (
    `[#${seq}] ${at} direction=${direction} session=${sessionId} ` +
    `bytes=${bytes} truncated=${truncated}\n${body || '(empty)'}`
  )
}

export function formatTrafficExport(events: TrafficEvent[], options: TrafficExportOptions): string {
  const list = Array.isArray(events) ? events : []
  const id = options.listenerId ?? ''
  const name = options.listenerName ? ` (${options.listenerName})` : ''
  const header = [
    '# uvscope traffic log',
    `# listener: ${id}${name}`,
    `# scope: ${options.scope}`,
    `# format: ${options.format}`,
    `# exportedAt: ${exportedAtIso(options.exportedAt)}`,
    `# events: ${list.length}`,
  ].join('\n')
  const blocks = [header, ...list.map((event) => formatTrafficEvent(event, options.format))]
  return `${blocks.join('\n\n')}\n`
}

export function trafficExportFilename(
  listenerId: string,
  scope: TrafficExportScope,
  format: TrafficExportFormat,
  at: Date = new Date(),
): string {
  const safeId = String(listenerId || 'listener').replace(/[^A-Za-z0-9._-]+/g, '_') || 'listener'
  const stamp =
    `${at.getFullYear()}${pad2(at.getMonth() + 1)}${pad2(at.getDate())}` +
    `-${pad2(at.getHours())}${pad2(at.getMinutes())}${pad2(at.getSeconds())}`
  return `uvscope-traffic-${safeId}-${scope}-${format}-${stamp}.txt`
}
