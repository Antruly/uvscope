export interface BinaryPayload {
  length?: number
  truncated?: boolean
  encoding?: string
  text?: string
  base64?: string
  hex?: string
}

export function base64ToBytes(value: string): Uint8Array {
  try {
    const binary = atob(value)
    const bytes = new Uint8Array(binary.length)
    for (let i = 0; i < binary.length; i += 1) bytes[i] = binary.charCodeAt(i)
    return bytes
  } catch {
    return new Uint8Array(0)
  }
}

export function bytesToHex(bytes: Uint8Array): string {
  if (!bytes.length) return ''
  const parts: string[] = []
  for (let i = 0; i < bytes.length; i += 1) {
    parts.push(bytes[i].toString(16).padStart(2, '0'))
  }
  return parts.join(' ')
}

/**
 * Render bytes as printable ASCII. Whitespace that is meaningful in wire
 * payloads (LF and TAB) is preserved; every other non-printable byte becomes
 * a dot so the output is stable and single-line-safe in a log view.
 */
export function bytesToAscii(bytes: Uint8Array): string {
  let out = ''
  for (let i = 0; i < bytes.length; i += 1) {
    const byte = bytes[i]
    if (byte === 0x0a) out += '\n'
    else if (byte === 0x09) out += '\t'
    else if (byte >= 0x20 && byte <= 0x7e) out += String.fromCharCode(byte)
    else out += '.'
  }
  return out
}

export function payloadAscii(payload?: BinaryPayload | null): string {
  if (!payload) return ''
  if (payload.encoding !== 'base64' && typeof payload.text === 'string') return payload.text
  if (typeof payload.text === 'string' && payload.text.length) return payload.text
  if (payload.base64) return bytesToAscii(base64ToBytes(payload.base64))
  if (payload.hex) return bytesToAscii(hexToBytes(payload.hex))
  return ''
}

export function payloadHex(payload?: BinaryPayload | null): string {
  if (!payload) return ''
  if (typeof payload.hex === 'string' && payload.hex.length) return payload.hex
  if (payload.base64) return bytesToHex(base64ToBytes(payload.base64))
  if (typeof payload.text === 'string' && payload.text.length) {
    return bytesToHex(new TextEncoder().encode(payload.text))
  }
  return ''
}

export function hexToBytes(value: string): Uint8Array {
  const clean = value.replace(/\s+/g, '')
  if (!clean || clean.length % 2 !== 0 || /[^0-9a-fA-F]/.test(clean)) return new Uint8Array(0)
  const bytes = new Uint8Array(clean.length / 2)
  for (let i = 0; i < bytes.length; i += 1) {
    bytes[i] = Number.parseInt(clean.slice(i * 2, i * 2 + 2), 16)
  }
  return bytes
}

export function payloadLength(payload?: BinaryPayload | null): number {
  if (!payload) return 0
  if (typeof payload.length === 'number') return payload.length
  if (payload.base64) return base64ToBytes(payload.base64).length
  if (payload.hex) return hexToBytes(payload.hex).length
  if (typeof payload.text === 'string') return new TextEncoder().encode(payload.text).length
  return 0
}

export function payloadIsEmpty(payload?: BinaryPayload | null): boolean {
  if (!payload) return true
  return payloadLength(payload) === 0 && !payload.text && !payload.base64 && !payload.hex
}

export function formatBytes(bytes = 0): string {
  if (!bytes) return '0 B'
  if (bytes < 1024) return `${bytes} B`
  if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`
  return `${(bytes / 1024 / 1024).toFixed(2)} MB`
}
