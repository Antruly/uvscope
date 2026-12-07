export interface TerminalSession {
  id: string
  ownerId: number
  owner: string
  name: string
  shell: string
  cwd: string
  state: 'starting' | 'running' | 'closing' | 'exited' | 'error'
  error?: string
  exitCode?: number
  cols: number
  rows: number
  createdAt: string
  exitedAt?: string
  lastActivity?: string
  nextSeq?: number
  bufferedBytes?: number
}

export const terminalDarkTheme = {
  background: '#0b1018',
  foreground: '#d7e0ea',
  cursor: '#4be3c2',
  cursorAccent: '#0b1018',
  selectionBackground: '#294357',
  black: '#141b25',
  red: '#ff6b81',
  green: '#5ee2a0',
  yellow: '#f0c674',
  blue: '#7c9cff',
  magenta: '#d18aff',
  cyan: '#4be3c2',
  white: '#d7e0ea',
  brightBlack: '#64748b',
  brightRed: '#ff8a9b',
  brightGreen: '#82f0bb',
  brightYellow: '#ffd98e',
  brightBlue: '#a3b8ff',
  brightMagenta: '#e3b3ff',
  brightCyan: '#8af5df',
  brightWhite: '#ffffff',
}

export const terminalLightTheme = {
  background: '#fbfcfe',
  foreground: '#1f2937',
  cursor: '#0f766e',
  cursorAccent: '#fbfcfe',
  selectionBackground: '#c7d7ea',
  black: '#334155',
  red: '#b42318',
  green: '#047857',
  yellow: '#a16207',
  blue: '#1d4ed8',
  magenta: '#7e22ce',
  cyan: '#0f766e',
  white: '#475569',
  brightBlack: '#64748b',
  brightRed: '#dc2626',
  brightGreen: '#059669',
  brightYellow: '#ca8a04',
  brightBlue: '#2563eb',
  brightMagenta: '#9333ea',
  brightCyan: '#0d9488',
  brightWhite: '#0f172a',
}
