<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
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

interface DownloadItem {
  name: string
  url: string
  size: number
}

interface Bookmark {
  name: string
  url: string
}

const auth = useAuthStore()
const i18n = useI18nStore()
const ui = useUiStore()
const desktop = useDesktopStore()
const t = i18n.t

const stage = ref<HTMLElement | null>(null)
const canvas = ref<HTMLCanvasElement | null>(null)
const textInput = ref<HTMLTextAreaElement | null>(null)
const composerInput = ref<HTMLInputElement | null>(null)
const composerText = ref('')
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
const downloads = ref<DownloadItem[]>([])
const downloadsOpen = ref(false)
const settingsOpen = ref(false)
const bookmarks = ref<Bookmark[]>([])
const homepage = ref('')
const downloadDir = ref('')
const storageKey = computed(() => `uvscope-browser-prefs:${auth.user?.id ?? 'anon'}`)
const frameWidth = ref(1280)
const frameHeight = ref(800)
const editingAddress = ref(false)

let socket: WebSocket | null = null
let sessionId = ''
let lastUrl = ''
let restoreAttempted = false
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
let composing = false

const isMobile = computed(() => desktop.isMobile)
const wsBase = computed(() => {
  if (!status.value) return ''
  return status.value.url.replace(/^https:/i, 'wss:').replace(/^http:/i, 'ws:')
})
const displayTitle = computed(() => pageTitle.value || t('browser.blank'))

function send(payload: Record<string, unknown>) {
  if (socket && socket.readyState === WebSocket.OPEN) {
    socket.send(JSON.stringify(payload))
  }
}

function configure(force = false) {
  if (!stage.value || !socket || socket.readyState !== WebSocket.OPEN) return
  const width = Math.max(320, Math.min(1600, Math.round(stage.value.clientWidth || 1280)))
  const height = Math.max(240, Math.min(1200, Math.round(stage.value.clientHeight || 800)))
  if (!force && width === configuredSize.width && height === configuredSize.height) return
  configuredSize = { width, height }
  send({
    type: 'configure',
    width,
    height,
    mobile: desktop.isMobile,
    deviceScaleFactor: Math.min(window.devicePixelRatio || 1, 2),
    downloadDir: downloadDir.value,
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

function loadPrefs() {
  try {
    const raw = localStorage.getItem(storageKey.value)
    if (!raw) return
    const data = JSON.parse(raw) as {
      bookmarks?: unknown
      homepage?: unknown
      downloadDir?: unknown
      lastUrl?: unknown
    }
    if (Array.isArray(data.bookmarks)) {
      bookmarks.value = data.bookmarks
        .filter(
          (item): item is Bookmark =>
            Boolean(item) &&
            typeof item === 'object' &&
            typeof (item as Bookmark).url === 'string' &&
            typeof (item as Bookmark).name === 'string',
        )
        .slice(0, 100)
    }
    if (typeof data.homepage === 'string') homepage.value = data.homepage
    if (typeof data.downloadDir === 'string') downloadDir.value = data.downloadDir
    if (typeof data.lastUrl === 'string') lastUrl = data.lastUrl
  } catch {
    // Preferences are a convenience.
  }
}

function savePrefs() {
  try {
    localStorage.setItem(
      storageKey.value,
      JSON.stringify({
        bookmarks: bookmarks.value,
        homepage: homepage.value,
        downloadDir: downloadDir.value,
        lastUrl,
      }),
    )
  } catch {
    // Preferences are a convenience.
  }
}

function saveSettings() {
  if (homepage.value.trim()) {
    const home = normalize(homepage.value)
    if (!home) {
      ui.notify('warning', t('browser.invalidUrl'))
      return
    }
    homepage.value = home
  } else {
    homepage.value = ''
  }
  savePrefs()
  settingsOpen.value = false
  configure(true)
  ui.notify('success', t('browser.settingsSaved'))
}

function goHome() {
  if (!homepage.value) {
    settingsOpen.value = true
    return
  }
  go(homepage.value)
}

function addBookmark() {
  const url = pageUrl.value || address.value
  if (!url || url === 'about:blank') {
    ui.notify('warning', t('browser.bookmarkInvalid'))
    return
  }
  if (bookmarks.value.some((item) => item.url === url)) {
    ui.notify('info', t('browser.bookmarkExists'))
    return
  }
  bookmarks.value = [{ name: pageTitle.value || url, url }, ...bookmarks.value].slice(0, 100)
  savePrefs()
  ui.notify('success', t('browser.bookmarkAdded'), pageTitle.value || url)
}

function removeBookmark(url: string) {
  bookmarks.value = bookmarks.value.filter((item) => item.url !== url)
  savePrefs()
}

function openBookmark(item: Bookmark) {
  settingsOpen.value = false
  go(item.url)
}

function toggleSettings() {
  settingsOpen.value = !settingsOpen.value
  if (settingsOpen.value) downloadsOpen.value = false
}

function toggleDownloads() {
  downloadsOpen.value = !downloadsOpen.value
  if (downloadsOpen.value) settingsOpen.value = false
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

function downloadHref(item: DownloadItem) {
  if (!status.value) return item.url
  return `${status.value.url}${item.url}`
}

function formatDownloadSize(size: number) {
  if (!size) return '0 B'
  const units = ['B', 'KB', 'MB', 'GB']
  let value = size
  let unit = 0
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024
    unit += 1
  }
  return `${value >= 10 || unit === 0 ? Math.round(value) : value.toFixed(1)} ${units[unit]}`
}

function triggerDownload(item: DownloadItem) {
  const link = document.createElement('a')
  link.href = downloadHref(item)
  link.download = item.name
  link.rel = 'noopener'
  document.body.appendChild(link)
  link.click()
  link.remove()
}

function onDownload(message: Record<string, unknown>) {
  const item: DownloadItem = {
    name: String(message.name || 'download'),
    url: String(message.url || ''),
    size: Number(message.size || 0),
  }
  if (!item.url) return
  downloads.value = [item, ...downloads.value].slice(0, 20)
  ui.notify('success', t('browser.download'), item.name)
  triggerDownload(item)
}

function focusComposer() {
  composerInput.value?.focus({ preventScroll: true })
}

function focusPage() {
  if (desktop.isMobile) {
    focusComposer()
    return
  }
  textInput.value?.focus({ preventScroll: true })
}

function sendComposer() {
  const text = composerText.value
  if (!text) return
  send({ type: 'text', text })
  composerText.value = ''
  focusComposer()
}

function sendEnter() {
  const payload = {
    type: 'key',
    action: 'down',
    key: 'Enter',
    code: 'Enter',
    ctrl: false,
    alt: false,
    shift: false,
    meta: false,
  }
  send(payload)
  send({ ...payload, action: 'up' })
  focusComposer()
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
  if (composing) return
  const value = textInput.value?.value || ''
  if (!value) return
  send({ type: 'text', text: value })
  if (textInput.value) textInput.value.value = ''
}

function onCompositionStart() {
  composing = true
}

function onCompositionEnd(event: CompositionEvent) {
  composing = false
  const value = event.data || textInput.value?.value || ''
  if (value) send({ type: 'text', text: value })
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
  if (!connected.value || composing) return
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
  if (!connected.value || composing) return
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
      if (lastUrl !== url) {
        lastUrl = url
        savePrefs()
      }
    } else if (url === 'about:blank' && lastUrl && !restoreAttempted) {
      restoreAttempted = true
      send({ type: 'navigate', url: lastUrl })
    }
  } else if (message.type === 'error') {
    errorText.value = String(message.message || t('browser.error'))
  } else if (message.type === 'download') {
    onDownload(message)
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
    restoreAttempted = false
    configure()
    if (!started.value && !lastUrl && homepage.value) {
      window.setTimeout(() => {
        if (!started.value) go(homepage.value)
      }, 300)
    }
    window.clearInterval(pongTimer)
    pongTimer = window.setInterval(() => send({ type: 'ping' }), 20000)
  }
  current.onmessage = (event) => {
    if (typeof event.data === 'string') handleMessage(event.data)
    else if (event.data instanceof ArrayBuffer) handleBinary(event.data)
  }
  current.onclose = (event) => {
    if (socket === current) socket = null
    connected.value = false
    connecting.value = false
    window.clearInterval(pongTimer)
    if (unmounted) return
    if (event.code === 1012) {
      socket = null
      errorText.value = t('browser.takenOver')
      return
    }
    if (socket && socket !== current) return
    scheduleReconnect()
  }
  current.onerror = () => {
    connecting.value = false
  }
}

function reconnectNow() {
  reconnectAttempts = 0
  errorText.value = ''
  connect()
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
  sessionId = `browser-${auth.user?.id ?? 'anon'}`
  loadPrefs()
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
      <button class="browser__icon" type="button" :title="t('browser.home')" @click="goHome">
        <Icon name="home" :size="15" />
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
      <button class="browser__icon" type="button" :title="t('browser.bookmark')" @click="addBookmark">
        <Icon name="star" :size="15" />
      </button>
      <button class="browser__icon" type="button" :title="t('browser.bookmarks')" @click="toggleSettings">
        <Icon name="bookmark" :size="15" />
      </button>
      <button class="browser__icon" type="button" :title="t('browser.paste')" @click="pasteClipboard">
        <Icon name="copy" :size="15" />
      </button>
      <button class="browser__icon browser__icon--badge" type="button" :title="t('browser.downloads')" @click="toggleDownloads">
        <Icon name="download" :size="15" />
        <span v-if="downloads.length" class="browser__badge">{{ downloads.length }}</span>
      </button>
      <button class="browser__icon" type="button" :disabled="!pageUrl" :title="t('browser.openExternal')" @click="openExternal">
        <Icon name="external" :size="15" />
      </button>
    </div>

    <div v-if="downloadsOpen" class="browser__downloads" @pointerdown.stop>
      <header class="browser__downloads-head">
        <strong>{{ t('browser.downloads') }}</strong>
        <button class="browser__icon" type="button" :title="t('browser.close')" @click="downloadsOpen = false">
          <Icon name="close" :size="14" />
        </button>
      </header>
      <a
        v-for="item in downloads"
        :key="item.url"
        class="browser__download-row"
        :href="downloadHref(item)"
        :download="item.name"
        :title="item.name"
      >
        <Icon name="download" :size="14" />
        <span>{{ item.name }}</span>
        <small>{{ formatDownloadSize(item.size) }}</small>
      </a>
      <p v-if="!downloads.length" class="browser__downloads-empty">{{ t('browser.noDownloads') }}</p>
    </div>

    <div v-if="settingsOpen" class="browser__settings" @pointerdown.stop>
      <header class="browser__downloads-head">
        <strong>{{ t('browser.settings') }}</strong>
        <button class="browser__icon" type="button" :title="t('browser.close')" @click="settingsOpen = false">
          <Icon name="close" :size="14" />
        </button>
      </header>

      <label class="browser__setting">
        <span>{{ t('browser.homepage') }}</span>
        <input v-model="homepage" type="text" inputmode="url" placeholder="https://example.com" />
      </label>
      <label class="browser__setting">
        <span>{{ t('browser.downloadDir') }}</span>
        <input
          v-model="downloadDir"
          type="text"
          placeholder="~/.local/share/uvscope/browser-downloads"
        />
        <small>{{ t('browser.downloadDirHint') }}</small>
      </label>
      <div class="browser__settings-actions">
        <button class="browser__settings-save" type="button" @click="saveSettings">
          {{ t('browser.save') }}
        </button>
      </div>

      <h4 class="browser__settings-title">{{ t('browser.bookmarks') }}</h4>
      <div v-for="item in bookmarks" :key="item.url" class="browser__bookmark">
        <button class="browser__bookmark-open" type="button" :title="item.url" @click="openBookmark(item)">
          {{ item.name }}
        </button>
        <button class="browser__icon" type="button" :title="t('browser.remove')" @click="removeBookmark(item.url)">
          <Icon name="close" :size="13" />
        </button>
      </div>
      <p v-if="!bookmarks.length" class="browser__downloads-empty">{{ t('browser.noBookmarks') }}</p>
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
        @compositionstart="onCompositionStart"
        @compositionend="onCompositionEnd"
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

    <div class="browser__composer">
      <button class="browser__composer-icon" type="button" :title="t('browser.keyboard')" @click="focusComposer">
        <Icon name="keyboard" :size="16" />
      </button>
      <input
        ref="composerInput"
        v-model="composerText"
        class="browser__composer-input"
        type="text"
        enterkeyhint="send"
        autocomplete="off"
        autocapitalize="off"
        autocorrect="off"
        spellcheck="false"
        :placeholder="t('browser.typePlaceholder')"
        @keydown.enter.prevent="sendComposer"
      />
      <button class="browser__composer-send" type="button" :disabled="!composerText" @click="sendComposer">
        <Icon name="send" :size="14" />
        <span>{{ t('browser.send') }}</span>
      </button>
      <button class="browser__composer-icon" type="button" :title="t('browser.enter')" @click="sendEnter">
        <Icon name="arrow-right" :size="15" />
      </button>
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
  position: relative;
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

.browser__icon--badge {
  position: relative;
}

.browser__badge {
  position: absolute;
  top: -3px;
  right: -3px;
  min-width: 15px;
  height: 15px;
  padding: 0 4px;
  border-radius: 999px;
  background: var(--accent);
  color: #04100d;
  font-size: 8.5px;
  font-weight: 800;
  line-height: 15px;
  text-align: center;
}

.browser__downloads,
.browser__settings {
  position: absolute;
  top: 46px;
  right: 8px;
  z-index: 20;
  width: min(420px, calc(100vw - 16px));
  max-height: min(360px, calc(100vh - 120px));
  overflow: auto;
  padding: 8px;
  border: 1px solid var(--border-strong);
  border-radius: 12px;
  background: rgba(12, 18, 27, 0.97);
  box-shadow: 0 22px 60px rgba(0, 0, 0, 0.5);
  backdrop-filter: blur(20px);
}

.browser__downloads-head {
  display: flex;
  align-items: center;
  justify-content: space-between;
  padding: 2px 4px 7px;
  color: var(--text);
  font-size: 12px;
}

.browser__downloads-head .browser__icon {
  width: 26px;
  height: 26px;
}

.browser__download-row {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 7px 8px;
  border-radius: 7px;
  color: var(--text);
  text-decoration: none;
  font-size: 11.5px;
}

.browser__download-row:hover {
  background: var(--panel-hover);
}

.browser__download-row span {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.browser__download-row small {
  color: var(--faint);
  font-size: 10px;
}

.browser__downloads-empty {
  margin: 14px 4px;
  color: var(--faint);
  font-size: 11px;
  text-align: center;
}

.browser__setting {
  display: flex;
  flex-direction: column;
  gap: 5px;
  padding: 6px 4px;
  color: var(--muted);
  font-size: 11px;
}

.browser__setting input {
  height: 32px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-family: var(--font-mono);
  font-size: 12px;
}

.browser__setting small {
  color: var(--faint);
  font-size: 9.5px;
  line-height: 1.5;
}

.browser__settings-actions {
  display: flex;
  justify-content: flex-end;
  padding: 4px 4px 8px;
}

.browser__settings-save {
  height: 30px;
  padding: 0 12px;
  border: 1px solid rgba(var(--accent-rgb), 0.35);
  border-radius: 8px;
  background: rgba(var(--accent-rgb), 0.1);
  color: var(--accent);
  font-size: 11.5px;
  cursor: pointer;
}

.browser__settings-title {
  margin: 8px 4px 4px;
  color: var(--faint);
  font-size: 9.5px;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}

.browser__bookmark {
  display: flex;
  align-items: center;
  gap: 4px;
  padding: 2px;
}

.browser__bookmark-open {
  flex: 1;
  min-width: 0;
  height: 30px;
  padding: 0 7px;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  border: 0;
  border-radius: 7px;
  background: transparent;
  color: var(--text);
  font-size: 11.5px;
  text-align: left;
  cursor: pointer;
}

.browser__bookmark-open:hover {
  background: var(--panel-hover);
}

.browser__bookmark .browser__icon {
  width: 26px;
  height: 26px;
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

.browser__composer {
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 6px 8px calc(6px + env(safe-area-inset-bottom, 0px));
  border-top: 1px solid var(--border);
  background: var(--panel);
  flex: 0 0 auto;
}

.browser__composer-icon {
  display: grid;
  place-items: center;
  width: 30px;
  height: 30px;
  flex: 0 0 auto;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--muted);
  cursor: pointer;
}

.browser__composer-input {
  flex: 1;
  min-width: 0;
  height: 32px;
  padding: 0 10px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 16px;
}

.browser__composer-input:focus {
  outline: 2px solid rgba(var(--accent-rgb), 0.3);
  border-color: rgba(var(--accent-rgb), 0.45);
}

.browser__composer-send {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 4px;
  height: 32px;
  padding: 0 10px;
  flex: 0 0 auto;
  border: 1px solid rgba(var(--accent-rgb), 0.35);
  border-radius: 8px;
  background: rgba(var(--accent-rgb), 0.1);
  color: var(--accent);
  font-size: 11.5px;
  cursor: pointer;
}

.browser__composer-send:disabled {
  opacity: 0.45;
  cursor: default;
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

  .browser__composer-send {
    width: 34px;
    padding: 0;
  }

  .browser__composer-send span {
    display: none;
  }
}
</style>
