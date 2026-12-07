<script setup lang="ts">
import { computed, nextTick, onBeforeUnmount, onMounted, ref } from 'vue'
import Icon from '../components/Icon.vue'
import { errorMessage, get } from '../api'
import { useAuthStore } from '../stores/auth'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'
import { useDesktopStore } from '../stores/desktop'

defineOptions({ name: 'BrowserApp' })

interface BrowserStatus {
  ok: boolean
  url: string
  token: string
  proxyPort: number
  agentPort: number
}

const auth = useAuthStore()
const i18n = useI18nStore()
const ui = useUiStore()
const desktop = useDesktopStore()
const t = i18n.t

const stage = ref<HTMLElement | null>(null)
const canvas = ref<HTMLCanvasElement | null>(null)
const textInput = ref<HTMLTextAreaElement | null>(null)
const addressInput = ref<HTMLInputElement | null>(null)

const status = ref<BrowserStatus | null>(null)
const loading = ref(true)
const connecting = ref(false)
const connected = ref(false)
const errorText = ref('')
const address = ref('')
const pageUrl = ref('')
const pageTitle = ref('')
const canBack = ref(false)
const canForward = ref(false)
const pageLoading = ref(false)
const started = ref(false)
const frameWidth = ref(1280)
const frameHeight = ref(800)
const editingAddress = ref(false)

let socket: WebSocket | null = null
let sessionId = ''
let lastUrl = ''
let reconnectAttempts = 0
let reconnectTimer: number | undefined
let unmounted = false
let pongTimer: number | undefined
let drawing = false
let pendingFrame: Blob | null = null
let resizeTimer: number | undefined
let configuredSize = { width: 0, height: 0 }
let pointerPoints = new Map<number, { x: number; y: number }>()
let mouseDown = false

const isMobile = computed(() => desktop.isMobile)
const wsBase = computed(() => {
  if (!status.value) return ''
  return status.value.url.replace(/^https:/i, 'wss:').replace(/^http:/i, 'ws:')
})
const displayTitle = computed(() => pageTitle.value || t('browser.blank'))

function makeSessionId() {
  if (window.crypto?.randomUUID) return window.crypto.randomUUID()
  return `s-${Date.now()}-${Math.random().toString(16).slice(2)}`
}

function send(payload: Record<string, unknown>) {
  if (socket && socket.readyState === WebSocket.OPEN) {
    socket.send(JSON.stringify(payload))
  }
}

function configure() {
  if (!stage.value || !socket || socket.readyState !== WebSocket.OPEN) return
  const width = Math.max(320, Math.min(1600, Math.round(stage.value.clientWidth || 1280)))
  const height = Math.max(240, Math.min(1200, Math.round(stage.value.clientHeight || 800)))
  if (width === configuredSize.width && height === configuredSize.height) return
  configuredSize = { width, height }
  send({
    type: 'configure',
    width,
    height,
    mobile: desktop.isMobile,
    deviceScaleFactor: Math.min(window.devicePixelRatio || 1, 2),
  })
}

function normalize(input: string) {
  let value = input.trim()
  if (!value) return ''
  if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(value)) value = `https://${value}`
  try {
    const parsed = new URL(value)
    if (parsed.protocol !== 'http:' && parsed.protocol !== 'https:') return ''
    return parsed.toString()
  } catch {
    return ''
  }
}

function go(target?: string) {
  const url = normalize(target ?? address.value)
  if (!url) {
    ui.notify('warning', t('browser.invalidUrl'))
    return
  }
  address.value = url
  lastUrl = url
  started.value = true
  errorText.value = ''
  send({ type: 'navigate', url })
  focusPage()
}

function back() {
  send({ type: 'back' })
}

function forward() {
  send({ type: 'forward' })
}

function reload() {
  send({ type: 'reload' })
}

async function pasteClipboard() {
  try {
    const text = await navigator.clipboard.readText()
    if (text) send({ type: 'text', text })
  } catch {
    ui.notify('warning', t('browser.clipboardDenied'))
  }
}

function openExternal() {
  const url = pageUrl.value || address.value
  if (url) window.open(url, '_blank', 'noopener,noreferrer')
}

function focusPage() {
  void nextTick(() => textInput.value?.focus())
}

function stagePoint(event: PointerEvent | WheelEvent | MouseEvent) {
  if (!canvas.value) return { x: 0, y: 0 }
  const rect = canvas.value.getBoundingClientRect()
  const x = ((event.clientX - rect.left) / Math.max(1, rect.width)) * frameWidth.value
  const y = ((event.clientY - rect.top) / Math.max(1, rect.height)) * frameHeight.value
  return {
    x: Math.max(0, Math.min(frameWidth.value - 1, Math.round(x))),
    y: Math.max(0, Math.min(frameHeight.value - 1, Math.round(y))),
  }
}

function pointerDown(event: PointerEvent) {
  if (!connected.value) return
  focusPage()
  if (event.pointerType === 'touch') {
    const point = stagePoint(event)
    pointerPoints.set(event.pointerId, point)
    send({ type: 'touch', action: 'start', points: [...pointerPoints.values()] })
    canvas.value?.setPointerCapture(event.pointerId)
    return
  }
  const point = stagePoint(event)
  mouseDown = true
  send({ type: 'mouse', action: 'move', ...point })
  send({
    type: 'mouse',
    action: 'down',
    ...point,
    button: event.button === 2 ? 'right' : event.button === 1 ? 'middle' : 'left',
  })
  canvas.value?.setPointerCapture(event.pointerId)
}

function pointerMove(event: PointerEvent) {
  if (!connected.value) return
  if (event.pointerType === 'touch') {
    if (!pointerPoints.has(event.pointerId)) return
    pointerPoints.set(event.pointerId, stagePoint(event))
    send({ type: 'touch', action: 'move', points: [...pointerPoints.values()] })
    return
  }
  if (!mouseDown) return
  send({ type: 'mouse', action: 'move', ...stagePoint(event) })
}

function pointerUp(event: PointerEvent) {
  if (!connected.value) return
  if (event.pointerType === 'touch') {
    pointerPoints.delete(event.pointerId)
    send({ type: 'touch', action: 'end', points: [...pointerPoints.values()] })
    return
  }
  if (!mouseDown) return
  mouseDown = false
  send({
    type: 'mouse',
    action: 'up',
    ...stagePoint(event),
    button: event.button === 2 ? 'right' : event.button === 1 ? 'middle' : 'left',
  })
}

function onWheel(event: WheelEvent) {
  if (!connected.value) return
  event.preventDefault()
  const scale = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? 400 : 1
  send({
    type: 'wheel',
    ...stagePoint(event),
    deltaX: event.deltaX * scale,
    deltaY: event.deltaY * scale,
  })
}

function onContextMenu(event: MouseEvent) {
  event.preventDefault()
  if (!connected.value) return
  const point = stagePoint(event)
  send({ type: 'mouse', action: 'down', ...point, button: 'right' })
  send({ type: 'mouse', action: 'up', ...point, button: 'right' })
}

function onPageInput() {
  const value = textInput.value?.value || ''
  if (!value) return
  send({ type: 'text', text: value })
  if (textInput.value) textInput.value.value = ''
}

const specialKeys = new Set([
  'Enter',
  'Backspace',
  'Delete',
  'Tab',
  'Escape',
  'ArrowLeft',
  'ArrowRight',
  'ArrowUp',
  'ArrowDown',
  'Home',
  'End',
  'PageUp',
  'PageDown',
])

function onPageKeyDown(event: KeyboardEvent) {
  if (!connected.value) return
  const combo = event.ctrlKey || event.metaKey || event.altKey
  if (combo && (event.key === 'v' || event.key === 'V')) {
    event.preventDefault()
    void pasteClipboard()
    return
  }
  if (!specialKeys.has(event.key) && !combo) return
  event.preventDefault()
  const payload = {
    type: 'key',
    action: 'down',
    key: event.key,
    code: event.code,
    text: event.key.length === 1 ? event.key : undefined,
    ctrl: event.ctrlKey,
    alt: event.altKey,
    shift: event.shiftKey,
    meta: event.metaKey,
  }
  send(payload)
  send({ ...payload, action: 'up', text: undefined })
}

function onPageKeyUp(event: KeyboardEvent) {
  if (!connected.value) return
  if (!specialKeys.has(event.key) && !(event.ctrlKey || event.metaKey || event.altKey)) return
  event.preventDefault()
}

async function drawFrame(blob: Blob) {
  if (drawing) {
    pendingFrame = blob
    return
  }
  drawing = true
  try {
    const bitmap = await createImageBitmap(blob)
    if (canvas.value) {
      if (canvas.value.width !== bitmap.width || canvas.value.height !== bitmap.height) {
        canvas.value.width = bitmap.width
        canvas.value.height = bitmap.height
      }
      const context = canvas.value.getContext('2d')
      context?.drawImage(bitmap, 0, 0, canvas.value.width, canvas.value.height)
    }
    bitmap.close()
  } catch {
    // A dropped frame is not fatal.
  } finally {
    drawing = false
    const next = pendingFrame
    pendingFrame = null
    if (next) void drawFrame(next)
  }
}

function handleBinary(buffer: ArrayBuffer) {
  if (buffer.byteLength < 5) return
  const view = new DataView(buffer)
  const headerLength = view.getUint32(0)
  if (headerLength <= 0 || headerLength + 4 > buffer.byteLength) return
  let header: { type?: string; width?: number; height?: number }
  try {
    header = JSON.parse(new TextDecoder().decode(new Uint8Array(buffer, 4, headerLength)))
  } catch {
    return
  }
  if (header.type !== 'frame') return
  frameWidth.value = header.width || frameWidth.value
  frameHeight.value = header.height || frameHeight.value
  const jpeg = new Blob([new Uint8Array(buffer, 4 + headerLength)], { type: 'image/jpeg' })
  void drawFrame(jpeg)
}

function handleMessage(raw: string) {
  let message: Record<string, unknown>
  try {
    message = JSON.parse(raw) as Record<string, unknown>
  } catch {
    return
  }
  if (message.type === 'state') {
    const url = String(message.url || '')
    pageUrl.value = url
    pageTitle.value = String(message.title || '')
    canBack.value = Boolean(message.canGoBack)
    canForward.value = Boolean(message.canGoForward)
    pageLoading.value = Boolean(message.loading)
    if (!editingAddress.value && url && url !== 'about:blank') address.value = url
    if (url && url !== 'about:blank') {
      started.value = true
      lastUrl = url
    }
  } else if (message.type === 'error') {
    errorText.value = String(message.message || t('browser.error'))
  } else if (message.type === 'notice') {
    ui.notify('info', t('browser.notice'), String(message.message || ''))
  }
}

async function fetchStatus() {
  const response = await get<BrowserStatus>('/api/browser/status')
  status.value = response
}

function scheduleReconnect() {
  if (unmounted || reconnectAttempts >= 5) {
    errorText.value = t('browser.disconnected')
    return
  }
  reconnectAttempts += 1
  const delay = Math.min(5000, 600 * reconnectAttempts)
  window.clearTimeout(reconnectTimer)
  reconnectTimer = window.setTimeout(() => connect(true), delay)
}

function connect(reconnect = false) {
  if (unmounted) return
  if (!status.value) return
  if (socket && socket.readyState <= WebSocket.OPEN) return
  connecting.value = true
  errorText.value = ''
  const url = `${wsBase.value}/ws?token=${encodeURIComponent(status.value.token)}&session=${encodeURIComponent(sessionId)}`
  const current = new WebSocket(url)
  socket = current
  current.binaryType = 'arraybuffer'

  current.onopen = () => {
    if (unmounted) return
    connected.value = true
    connecting.value = false
    reconnectAttempts = 0
    configuredSize = { width: 0, height: 0 }
    configure()
    if (reconnect && lastUrl) send({ type: 'navigate', url: lastUrl })
    window.clearInterval(pongTimer)
    pongTimer = window.setInterval(() => send({ type: 'ping' }), 20000)
  }
  current.onmessage = (event) => {
    if (typeof event.data === 'string') handleMessage(event.data)
    else if (event.data instanceof ArrayBuffer) handleBinary(event.data)
  }
  current.onclose = () => {
    if (socket === current) socket = null
    connected.value = false
    connecting.value = false
    window.clearInterval(pongTimer)
    if (!unmounted) scheduleReconnect()
  }
  current.onerror = () => {
    connecting.value = false
  }
}

function reconnectNow() {
  reconnectAttempts = 0
  sessionId = makeSessionId()
  errorText.value = ''
  connect(Boolean(lastUrl))
}

function onAddressFocus() {
  editingAddress.value = true
}

function onAddressBlur() {
  editingAddress.value = false
  if (pageUrl.value && pageUrl.value !== 'about:blank') address.value = pageUrl.value
}

let observer: ResizeObserver | null = null

onMounted(async () => {
  sessionId = makeSessionId()
  try {
    await fetchStatus()
    if (!auth.canUseBrowser) {
      errorText.value = t('browser.permission')
      loading.value = false
      return
    }
    connect(false)
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    loading.value = false
  }
  if (stage.value) {
    observer = new ResizeObserver(() => {
      window.clearTimeout(resizeTimer)
      resizeTimer = window.setTimeout(configure, 260)
    })
    observer.observe(stage.value)
  }
})

onBeforeUnmount(() => {
  unmounted = true
  window.clearTimeout(reconnectTimer)
  window.clearInterval(pongTimer)
  window.clearTimeout(resizeTimer)
  observer?.disconnect()
  if (socket) {
    socket.onclose = null
    socket.close()
    socket = null
  }
})
</script>

<template>
  <div class="browser-app">
    <div class="browser__bar">
      <button class="browser__icon" type="button" :disabled="!canBack" :title="t('browser.back')" @click="back">
        <Icon name="chevron-left" :size="16" />
      </button>
      <button class="browser__icon" type="button" :disabled="!canForward" :title="t('browser.forward')" @click="forward">
        <Icon name="chevron-right" :size="16" />
      </button>
      <button class="browser__icon" type="button" :title="t('browser.reload')" @click="reload">
        <Icon name="refresh" :size="15" :class="{ 'browser__spin': pageLoading }" />
      </button>
      <label class="browser__address">
        <Icon :name="status?.url?.startsWith('https') ? 'lock' : 'globe'" :size="13" />
        <input
          ref="addressInput"
          v-model="address"
          type="text"
          inputmode="url"
          :placeholder="t('browser.address')"
          :aria-label="t('browser.address')"
          @focus="onAddressFocus"
          @blur="onAddressBlur"
          @keydown.enter.prevent="go()"
        />
        <span v-if="pageLoading" class="browser__loading" />
      </label>
      <button class="browser__icon browser__icon--go" type="button" :title="t('browser.go')" @click="go()">
        <Icon name="arrow-right" :size="16" />
      </button>
      <button class="browser__icon" type="button" :title="t('browser.paste')" @click="pasteClipboard">
        <Icon name="copy" :size="15" />
      </button>
      <button class="browser__icon" type="button" :disabled="!pageUrl" :title="t('browser.openExternal')" @click="openExternal">
        <Icon name="external" :size="15" />
      </button>
    </div>

    <div v-if="errorText" class="browser__error">
      <span>{{ errorText }}</span>
      <button class="browser__retry" type="button" @click="reconnectNow">{{ t('browser.reconnect') }}</button>
    </div>

    <div ref="stage" class="browser__stage" :class="{ 'browser__stage--blank': !started }">
      <canvas
        ref="canvas"
        class="browser__canvas"
        @pointerdown="pointerDown"
        @pointermove="pointerMove"
        @pointerup="pointerUp"
        @pointercancel="pointerUp"
        @wheel="onWheel"
        @contextmenu="onContextMenu"
      />
      <textarea
        ref="textInput"
        class="browser__input"
        aria-hidden="true"
        autocomplete="off"
        autocapitalize="off"
        spellcheck="false"
        @input="onPageInput"
        @keydown="onPageKeyDown"
        @keyup="onPageKeyUp"
      />
      <div v-if="!started && !errorText" class="browser__start">
        <span class="browser__start-icon"><Icon name="globe" :size="30" /></span>
        <h2>{{ t('browser.startTitle') }}</h2>
        <p>{{ t('browser.startBody') }}</p>
        <div class="browser__start-hint">{{ t('browser.startHint') }}</div>
      </div>
      <div v-if="connecting" class="browser__overlay">
        <span class="browser__spinner" />
        <p>{{ t('browser.connecting') }}</p>
      </div>
      <div v-else-if="!connected && !loading" class="browser__overlay">
        <Icon name="globe" :size="30" />
        <p>{{ t('browser.disconnected') }}</p>
        <button class="button button--primary button--sm" type="button" @click="reconnectNow">
          {{ t('browser.reconnect') }}
        </button>
      </div>
    </div>

    <div class="browser__statusbar">
      <span class="browser__status-dot" :class="{ 'browser__status-dot--on': connected }" />
      <span class="browser__status-title">{{ displayTitle }}</span>
      <span class="browser__spacer" />
      <span v-if="isMobile" class="browser__mobile-hint">{{ t('browser.mobileHint') }}</span>
    </div>
  </div>
</template>

<style scoped>
.browser-app {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  background: #05080d;
  color: var(--text);
}

.browser__bar {
  display: flex;
  align-items: center;
  gap: 4px;
  padding: 7px 8px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  flex: 0 0 auto;
}

.browser__icon {
  display: grid;
  place-items: center;
  width: 30px;
  height: 30px;
  flex: 0 0 auto;
  border: 1px solid transparent;
  border-radius: 8px;
  background: transparent;
  color: var(--muted);
  cursor: pointer;
}

.browser__icon:hover:not(:disabled) {
  border-color: var(--border);
  background: var(--panel-hover);
  color: var(--text);
}

.browser__icon:disabled {
  opacity: 0.35;
  cursor: default;
}

.browser__icon--go {
  color: var(--accent);
}

.browser__address {
  display: flex;
  align-items: center;
  gap: 7px;
  height: 32px;
  min-width: 0;
  flex: 1;
  padding: 0 10px;
  border: 1px solid var(--border);
  border-radius: 9px;
  background: var(--panel-soft);
  color: var(--faint);
}

.browser__address input {
  flex: 1;
  min-width: 0;
  border: 0;
  outline: 0;
  background: transparent;
  color: var(--text);
  font-size: 12px;
  font-family: var(--font-mono);
}

.browser__loading {
  width: 12px;
  height: 12px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: browser-spin 0.8s linear infinite;
  flex: 0 0 auto;
}

.browser__error {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 7px 12px;
  border-bottom: 1px solid rgba(var(--danger-rgb), 0.3);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
  font-size: 11.5px;
  flex: 0 0 auto;
}

.browser__retry {
  height: 26px;
  padding: 0 9px;
  border: 1px solid rgba(var(--danger-rgb), 0.35);
  border-radius: 7px;
  background: transparent;
  color: var(--danger);
  font-size: 11px;
  cursor: pointer;
}

.browser__stage {
  position: relative;
  flex: 1;
  min-height: 0;
  display: flex;
  align-items: center;
  justify-content: center;
  overflow: hidden;
  background:
    radial-gradient(600px 400px at 50% 40%, rgba(124, 156, 255, 0.05), transparent 70%),
    #05080d;
}

.browser__stage--blank {
  background-image:
    linear-gradient(rgba(148, 163, 184, 0.04) 1px, transparent 1px),
    linear-gradient(90deg, rgba(148, 163, 184, 0.04) 1px, transparent 1px);
  background-size: 40px 40px;
}

.browser__canvas {
  display: block;
  max-width: 100%;
  max-height: 100%;
  width: auto;
  height: auto;
  background: #fff;
  outline: 0;
  touch-action: none;
  cursor: default;
}

.browser__stage--blank .browser__canvas {
  display: none;
}

.browser__input {
  position: absolute;
  top: 0;
  left: 0;
  width: 1px;
  height: 1px;
  padding: 0;
  border: 0;
  opacity: 0;
  pointer-events: none;
  resize: none;
}

.browser__start {
  position: absolute;
  inset: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 24px;
  text-align: center;
  color: var(--muted);
}

.browser__start-icon {
  display: grid;
  place-items: center;
  width: 68px;
  height: 68px;
  border: 1px solid rgba(var(--accent-rgb), 0.28);
  border-radius: 20px;
  background: rgba(var(--accent-rgb), 0.1);
  color: var(--accent);
}

.browser__start h2 {
  margin: 2px 0 0;
  color: var(--text-strong);
  font-size: 20px;
  letter-spacing: -0.03em;
}

.browser__start p {
  margin: 0;
  max-width: 430px;
  font-size: 12.5px;
  line-height: 1.7;
}

.browser__start-hint {
  margin-top: 4px;
  padding: 6px 11px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel);
  color: var(--faint);
  font-size: 10.5px;
}

.browser__overlay {
  position: absolute;
  inset: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  background: rgba(5, 8, 13, 0.72);
  color: var(--muted);
  font-size: 12px;
  text-align: center;
  backdrop-filter: blur(2px);
}

.browser__overlay p {
  margin: 0;
}

.browser__spinner {
  width: 22px;
  height: 22px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: browser-spin 0.8s linear infinite;
}

.browser__statusbar {
  display: flex;
  align-items: center;
  gap: 7px;
  height: 26px;
  padding: 0 10px;
  border-top: 1px solid var(--border);
  background: var(--panel);
  color: var(--faint);
  font-size: 10px;
  flex: 0 0 auto;
}

.browser__status-dot {
  width: 6px;
  height: 6px;
  border-radius: 50%;
  background: var(--faint);
}

.browser__status-dot--on {
  background: var(--ok);
  box-shadow: 0 0 7px rgba(var(--ok-rgb), 0.7);
}

.browser__status-title {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.browser__spacer {
  flex: 1;
}

.browser__mobile-hint {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.browser__spin {
  animation: browser-spin 0.8s linear infinite;
}

@keyframes browser-spin {
  to {
    transform: rotate(360deg);
  }
}

@media (max-width: 767px) {
  .browser__bar {
    gap: 2px;
    padding: 5px 6px;
    flex-wrap: wrap;
  }

  .browser__address {
    order: 10;
    flex-basis: 100%;
    height: 30px;
  }

  .browser__statusbar {
    height: 22px;
    font-size: 9px;
  }
}
</style>
