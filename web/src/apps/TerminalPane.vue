<script setup lang="ts">
import { nextTick, onBeforeUnmount, onMounted, ref, watch } from 'vue'
import { Terminal } from '@xterm/xterm'
import { FitAddon } from '@xterm/addon-fit'
import '@xterm/xterm/css/xterm.css'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'
import {
  terminalDarkTheme,
  terminalLightTheme,
  type TerminalSession,
} from './terminal-types'

const props = defineProps<{ session: TerminalSession }>()
const emit = defineEmits<{
  status: [state: string]
  exit: [code: number]
  denied: []
  error: [message: string]
}>()

const ui = useUiStore()
const i18n = useI18nStore()
const t = i18n.t

const host = ref<HTMLElement | null>(null)
let term: Terminal | null = null
let fitAddon: FitAddon | null = null
let socket: WebSocket | null = null
let observer: ResizeObserver | null = null
let resizeTimer: number | undefined
let reconnectTimer: number | undefined
let viewportHandler: (() => void) | null = null
let retry = 0
let disposed = false
let exited = false
let denied = false
let pendingInput = ''

function theme() {
  return ui.resolvedTheme === 'light' ? terminalLightTheme : terminalDarkTheme
}

function wsUrl(id: string) {
  const protocol = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  return `${protocol}//${window.location.host}/api/terminal/ws/${id}`
}

function setStatus(state: string) {
  emit('status', state)
}

function send(data: string) {
  if (!socket || socket.readyState !== WebSocket.OPEN) {
    pendingInput += data
    return
  }
  socket.send(JSON.stringify({ type: 'input', data }))
}

function sendResize() {
  if (!term || !socket || socket.readyState !== WebSocket.OPEN) return
  socket.send(JSON.stringify({ type: 'resize', cols: term.cols, rows: term.rows }))
}

function fit() {
  if (!host.value || !term || !fitAddon) return
  if (host.value.clientWidth < 20 || host.value.clientHeight < 20) return
  try {
    fitAddon.fit()
  } catch {
    // A hidden window cannot be measured; the next resize retries.
  }
}

function connect() {
  if (disposed || denied) return
  if (socket && socket.readyState <= WebSocket.OPEN) return
  const current = new WebSocket(wsUrl(props.session.id))
  socket = current
  current.binaryType = 'arraybuffer'
  setStatus('connecting')

  current.onopen = () => {
    if (disposed) return
    retry = 0
    setStatus('connected')
    fit()
    sendResize()
    if (pendingInput) {
      const data = pendingInput
      pendingInput = ''
      current.send(JSON.stringify({ type: 'input', data }))
    }
    term?.focus()
  }

  current.onmessage = (event) => {
    if (!term) return
    if (typeof event.data === 'string') {
      let message: Record<string, unknown>
      try {
        message = JSON.parse(event.data) as Record<string, unknown>
      } catch {
        term.write(event.data)
        return
      }
      if (message.type === 'attached') {
        term.reset()
        setStatus('connected')
      } else if (message.type === 'reset') {
        term.reset()
      } else if (message.type === 'exit') {
        const code = Number(message.code ?? -1)
        exited = true
        setStatus('exited')
        term.write(`\r\n\x1b[2m[${t('terminal.exitedWith', { code })}]\x1b[0m\r\n`)
        emit('exit', code)
      } else if (message.type === 'error') {
        const text = String(message.error || '')
        term.write(`\r\n\x1b[31m${text}\x1b[0m\r\n`)
        emit('error', text)
      }
    } else if (event.data instanceof ArrayBuffer) {
      term.write(new Uint8Array(event.data))
    }
  }

  current.onclose = (event) => {
    if (socket === current) socket = null
    if (disposed) return
    if (event.code === 1008 || event.code === 1002) {
      denied = true
      setStatus('denied')
      emit('denied')
      return
    }
    if (exited || props.session.state === 'exited' || props.session.state === 'error') {
      setStatus('disconnected')
      return
    }
    retry = Math.min(6, retry + 1)
    setStatus('reconnecting')
    window.clearTimeout(reconnectTimer)
    reconnectTimer = window.setTimeout(connect, Math.min(5000, 400 * retry))
  }

  current.onerror = () => {
    setStatus('disconnected')
  }
}

function attachClipboard(terminal: Terminal) {
  terminal.attachCustomKeyEventHandler((event) => {
    if (event.type !== 'keydown') return true
    if (!(event.ctrlKey || event.metaKey) || !event.shiftKey) return true
    if (event.code === 'KeyC') {
      const selection = terminal.getSelection()
      if (selection) void navigator.clipboard.writeText(selection).catch(() => {})
      return false
    }
    if (event.code === 'KeyV') {
      void navigator.clipboard
        .readText()
        .then((text) => send(text))
        .catch(() => {})
      return false
    }
    return true
  })
}

function createTerminal() {
  if (!host.value) return
  const terminal = new Terminal({
    cursorBlink: true,
    fontFamily: "'JetBrains Mono', 'Cascadia Code', 'SFMono-Regular', Menlo, Consolas, monospace",
    fontSize: 13,
    lineHeight: 1,
    letterSpacing: 0,
    scrollback: 10000,
    allowProposedApi: true,
    convertEol: false,
    macOptionIsMeta: true,
    rightClickSelectsWord: true,
    theme: theme(),
  })
  const addon = new FitAddon()
  terminal.loadAddon(addon)
  terminal.open(host.value)
  term = terminal
  fitAddon = addon
  terminal.onData(send)
  terminal.onResize(() => sendResize())
  attachClipboard(terminal)
  terminal.resize(Math.max(20, props.session.cols || 100), Math.max(5, props.session.rows || 30))

  observer = new ResizeObserver(() => {
    window.clearTimeout(resizeTimer)
    resizeTimer = window.setTimeout(() => {
      fit()
      sendResize()
    }, 120)
  })
  observer.observe(host.value)

  if (window.visualViewport) {
    viewportHandler = () => fit()
    window.visualViewport.addEventListener('resize', viewportHandler)
  }

  connect()
  void nextTick(() => fit())
}

onMounted(async () => {
  await nextTick()
  createTerminal()
})

onBeforeUnmount(() => {
  disposed = true
  observer?.disconnect()
  observer = null
  if (viewportHandler && window.visualViewport) {
    window.visualViewport.removeEventListener('resize', viewportHandler)
    viewportHandler = null
  }
  window.clearTimeout(resizeTimer)
  window.clearTimeout(reconnectTimer)
  if (socket) {
    socket.onclose = null
    socket.close()
    socket = null
  }
  term?.dispose()
  term = null
  fitAddon = null
})

watch(
  () => ui.resolvedTheme,
  () => {
    if (term) term.options.theme = theme()
  },
)

defineExpose({
  send,
  fit,
  focus: () => term?.focus(),
  reconnect: () => {
    denied = false
    exited = false
    connect()
  },
})
</script>

<template>
  <div ref="host" class="terminal-pane" />
</template>

<style scoped>
.terminal-pane {
  width: 100%;
  height: 100%;
  min-height: 0;
  padding: 8px 10px 10px;
  background: var(--panel-soft);
  overflow: hidden;
}

.terminal-pane :deep(.xterm) {
  height: 100%;
}

.terminal-pane :deep(.xterm-viewport) {
  overflow-y: auto;
}
</style>
