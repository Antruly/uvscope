<script setup lang="ts">
import { computed, nextTick, onActivated, onBeforeUnmount, onDeactivated, onMounted, reactive, ref } from 'vue'
import { useRouter } from 'vue-router'
import Icon from '../components/Icon.vue'
import ListenerOptionsFields from '../components/ListenerOptionsFields.vue'
import ListenerTrafficPanel from '../components/ListenerTrafficPanel.vue'
import ListenerCapturePanel from '../components/ListenerCapturePanel.vue'
import { del, errorMessage, get, patch, post } from '../api'
import { formatBytes } from '../lib/binary'
import {
  CACHE_LIMIT_MAX_BYTES,
  CACHE_LIMIT_MIN_BYTES,
  cacheLimitToBytes,
  defaultListenerForm,
  formFromListener,
  isForwardingListener,
  type ListenerFormState,
  type ListenerInfo,
  type ManagedCertificate,
  type TrafficEvent,
} from '../lib/listeners'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'

defineOptions({ name: 'ListenersView' })

interface ListenerEvent {
  seq: number
  at: string
  type: string
  peer?: string
  sessionId?: string
  payload?: { length: number; encoding: string; text?: string; hex?: string; base64?: string; truncated?: boolean }
  error?: string
  partial?: boolean
  fin?: boolean
  reason?: string
  sni?: string
  alpn?: string | string[]
  version?: string
}

interface AcceptedSession {
  id: string
  listenerId: string
  peer: string
  state: string
  connectedAt?: string
  closedAt?: string
  sentBytes?: number
  receivedBytes?: number
  queuedWrites?: number
  nextSeq?: number
}

interface SessionEvent extends ListenerEvent {}

const router = useRouter()
const i18n = useI18nStore()
const t = i18n.t
const ui = useUiStore()

const createForm = reactive<ListenerFormState>(defaultListenerForm())
const creating = ref(false)

const listeners = ref<ListenerInfo[]>([])
const selectedId = ref('')
const listenerEvents = ref<ListenerEvent[]>([])
const listenerSeq = ref(0)
const sessions = ref<AcceptedSession[]>([])
const selectedSessionId = ref('')
const sessionEvents = ref<SessionEvent[]>([])
const sessionSeq = ref(0)
const trafficEvents = ref<TrafficEvent[]>([])
const trafficSeq = ref(0)
const clearingTraffic = ref(false)
const trafficLiveState = ref<'idle' | 'connecting' | 'open' | 'closed'>('idle')

const certificates = ref<ManagedCertificate[]>([])
const certLoading = ref(false)
const certError = ref('')

const editOpen = ref(false)
const editForm = ref<ListenerFormState>(defaultListenerForm())
const savingEdit = ref(false)

const payload = ref('')
const encoding = ref<'text' | 'hex'>('text')
const peerHost = ref('')
const peerPort = ref(0)
const sending = ref(false)
const eventLog = ref<HTMLElement | null>(null)
const sessionLog = ref<HTMLElement | null>(null)

let timer: number | undefined
let inFlight = false
let again = false
let trafficSocket: WebSocket | null = null
let trafficReconnectTimer: number | undefined
let trafficReconnectDelay = 1000
let trafficManualClose = false
let pageActive = false

const selected = computed(() => listeners.value.find((item) => item.id === selectedId.value) || null)
const selectedSession = computed(
  () => sessions.value.find((item) => item.id === selectedSessionId.value) || null,
)
const selectedForwarding = computed(() => isForwardingListener(selected.value))
const selectedCachePercent = computed(() => {
  const listener = selected.value
  if (!listener) return 0
  const limit = listener.cacheLimitBytes ?? 0
  if (limit <= 0) return 0
  return Math.max(0, Math.min(100, ((listener.captureBytes ?? 0) / limit) * 100))
})

function stateLabel(state: string) {
  return t(`listeners.state.${state}`)
}

function eventLabel(type: string) {
  return t(`listeners.event.${type}`)
}

function sessionEventLabel(type: string) {
  return t(`listeners.sessionEvent.${type}`)
}

function sessionStateLabel(state: string) {
  return t(`listeners.sessionState.${state}`)
}

function interceptLabel(value?: string) {
  if (value === 'https') return t('listeners.intercept.https')
  if (value === 'mysql-tls') return t('listeners.intercept.mysqlTls')
  return t('listeners.intercept.none')
}

function payloadText(value?: ListenerEvent['payload']) {
  if (!value) return ''
  return value.encoding === 'base64' ? value.hex || value.base64 || '' : value.text || ''
}

function tlsDetail(event: ListenerEvent) {
  const parts: string[] = []
  if (event.version) parts.push(event.version)
  if (event.alpn) parts.push(Array.isArray(event.alpn) ? event.alpn.join(', ') : String(event.alpn))
  if (event.sni) parts.push(`SNI ${event.sni}`)
  if (event.sessionId) parts.push(event.sessionId)
  return parts.join(' · ')
}

function eventText(event: ListenerEvent) {
  if (event.type === 'error') return event.error || ''
  if (event.type === 'datagram') return event.payload ? `${event.peer || ''} ${payloadText(event.payload)}` : event.peer || ''
  if (event.type === 'sent') return event.payload ? `${event.peer || ''} ${payloadText(event.payload)}` : event.peer || ''
  if (event.type === 'accepted') return event.sessionId ? `${event.sessionId} ${event.peer || ''}` : event.peer || ''
  if (event.type === 'session-closed') return event.sessionId || ''
  if (event.type === 'tls-hello' || event.type === 'tls-ready') return tlsDetail(event)
  return ''
}

function sessionEventText(event: SessionEvent) {
  if (event.type === 'error') return event.error || ''
  if (event.type === 'peer-closed') {
    return event.fin ? t('transport.session.finClean') : t('transport.session.finReset')
  }
  if (event.type === 'closed') return event.reason || ''
  if (event.type === 'tls-ready' || event.type === 'tls-hello') return tlsDetail(event)
  return payloadText(event.payload)
}

function formatTime(value?: string) {
  if (!value) return '—'
  return new Date(value).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' })
}

function scrollLogs() {
  void nextTick(() => {
    if (eventLog.value) eventLog.value.scrollTop = eventLog.value.scrollHeight
    if (sessionLog.value) sessionLog.value.scrollTop = sessionLog.value.scrollHeight
  })
}

function openTls() {
  void router.push('/tls')
}

async function loadCertificates() {
  certLoading.value = true
  certError.value = ''
  try {
    const response = await get<{ ok: boolean; certificates?: ManagedCertificate[]; error?: string }>(
      '/api/tls/certificates',
    )
    if (!response.ok) {
      certError.value = response.error || t('listeners.cert.loadFailed')
      return
    }
    certificates.value = response.certificates ?? []
  } catch (err) {
    certError.value = errorMessage(err)
  } finally {
    certLoading.value = false
  }
}

function validateCommons(form: ListenerFormState, mode: 'create' | 'edit'): boolean {
  if (mode === 'create') {
    const port = Number(form.port)
    if (!form.host.trim() || !Number.isFinite(port) || port < 1 || port > 65535) {
      ui.notify('warning', t('listeners.notify.hostRequired'))
      return false
    }
  }
  const forwardHost = form.forwardHost.trim()
  const forwardPort = Number(form.forwardPort) || 0
  if (forwardHost) {
    if (forwardPort < 1 || forwardPort > 65535) {
      ui.notify('warning', t('listeners.notify.forwardPortInvalid'))
      return false
    }
  } else if (forwardPort !== 0) {
    ui.notify('warning', t('listeners.notify.forwardRequired'))
    return false
  }
  if (form.intercept) {
    if (form.transport !== 'tcp') {
      ui.notify('warning', t('listeners.intercept.udpHint'))
      return false
    }
    if (!forwardHost || forwardPort <= 0) {
      ui.notify('warning', t('listeners.notify.interceptTargetRequired'))
      return false
    }
  }
  const cacheBytes = cacheLimitToBytes(Number(form.cacheLimitValue), form.cacheLimitUnit)
  if (!Number.isFinite(cacheBytes) || cacheBytes < CACHE_LIMIT_MIN_BYTES || cacheBytes > CACHE_LIMIT_MAX_BYTES) {
    ui.notify('warning', t('listeners.notify.cacheLimitInvalid'))
    return false
  }
  if (form.intercept) {
    if (form.certSource === 'managed' && !form.certId.trim()) {
      ui.notify('warning', t('listeners.notify.certRequired'))
      return false
    }
    if (form.certSource === 'pem' && (!form.certPem.trim() || !form.keyPem.trim())) {
      ui.notify('warning', t('listeners.notify.certPemRequired'))
      return false
    }
  }
  return true
}

function addCertPayload(body: Record<string, unknown>, form: ListenerFormState) {
  if (form.certSource === 'managed') {
    body.certId = form.certId.trim()
  } else if (form.certSource === 'ephemeral') {
    body.certId = ''
    body.certPem = ''
    body.keyPem = ''
  } else if (form.certSource === 'pem') {
    body.certPem = form.certPem
    body.keyPem = form.keyPem
  }
}

async function loadListeners() {
  try {
    const response = await get<{ ok: boolean; listeners: ListenerInfo[] }>('/api/transport/listeners')
    if (!response.ok) return
    listeners.value = response.listeners
    if (selectedId.value && !listeners.value.some((item) => item.id === selectedId.value)) {
      selectedId.value = ''
      editOpen.value = false
      savingEdit.value = false
      trafficEvents.value = []
      trafficSeq.value = 0
      closeTrafficSocket()
    }
  } catch {
    // Polling is best-effort.
  }
}

async function createListener() {
  if (!validateCommons(createForm, 'create')) return
  creating.value = true
  try {
    const forwardHost = createForm.forwardHost.trim()
    const intercept = createForm.transport === 'tcp' ? createForm.intercept : ''
    const body: Record<string, unknown> = {
      transport: createForm.transport,
      name: createForm.name.trim(),
      host: createForm.host.trim(),
      port: Number(createForm.port),
      autoStart: createForm.autoStart,
      start: createForm.startNow,
      isolated: createForm.isolated,
      forwardHost,
      forwardPort: forwardHost ? Number(createForm.forwardPort) : 0,
      sniff: createForm.sniff,
      intercept,
      cacheLimitBytes: cacheLimitToBytes(Number(createForm.cacheLimitValue), createForm.cacheLimitUnit),
    }
    if (intercept) addCertPayload(body, createForm)
    const response = await post<{ ok: boolean; listener?: string; error?: string }>(
      '/api/transport/listeners',
      body,
    )
    if (!response.ok || !response.listener) {
      ui.notify('error', t('listeners.notify.createFailed'), response.error)
      return
    }
    selectListener(response.listener)
    await refreshAll(true)
    ui.notify('success', t('listeners.notify.created'), `${createForm.host.trim()}:${createForm.port}`)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.createFailed'))
  } finally {
    creating.value = false
  }
}

function openEdit() {
  if (!selected.value) return
  editForm.value = formFromListener(selected.value)
  editOpen.value = true
  void loadCertificates()
}

function closeEdit() {
  editOpen.value = false
  savingEdit.value = false
}

async function updateListener() {
  const listener = selected.value
  if (!listener) return
  if (!validateCommons(editForm.value, 'edit')) return
  savingEdit.value = true
  try {
    const form = editForm.value
    const forwardHost = form.forwardHost.trim()
    const intercept = form.transport === 'tcp' ? form.intercept : ''
    const body: Record<string, unknown> = {
      name: form.name.trim(),
      forwardHost,
      forwardPort: forwardHost ? Number(form.forwardPort) : 0,
      sniff: form.sniff,
      intercept,
      cacheLimitBytes: cacheLimitToBytes(Number(form.cacheLimitValue), form.cacheLimitUnit),
      autoStart: form.autoStart,
      isolated: form.isolated,
    }
    if (intercept) addCertPayload(body, form)
    const response = await patch<{ ok: boolean; listener?: string; error?: string }>(
      `/api/transport/listeners/${listener.id}`,
      body,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.notify.updateFailed'), response.error)
      return
    }
    editOpen.value = false
    await refreshAll(true)
    ui.notify('success', t('listeners.notify.updated'), `${listener.host}:${listener.port}`)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.updateFailed'))
  } finally {
    savingEdit.value = false
  }
}

async function startListener(listener: ListenerInfo) {
  try {
    const response = await post<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}/start`,
    )
    if (!response.ok) ui.notify('error', t('listeners.notify.startFailed'), response.error)
    await refreshAll(true)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.startFailed'))
  }
}

async function stopListener(listener: ListenerInfo) {
  try {
    const response = await post<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}/stop`,
    )
    if (!response.ok) ui.notify('error', t('listeners.notify.stopFailed'), response.error)
    await refreshAll(true)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.stopFailed'))
  }
}

async function deleteListener(listener: ListenerInfo) {
  if (!window.confirm(t('listeners.confirm.delete'))) return
  try {
    const response = await del<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}`,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.notify.deleteFailed'), response.error)
      return
    }
    if (selectedId.value === listener.id) {
      selectedId.value = ''
      editOpen.value = false
      savingEdit.value = false
      trafficEvents.value = []
      trafficSeq.value = 0
      closeTrafficSocket()
    }
    await refreshAll(true)
    ui.notify('success', t('listeners.notify.deleted'))
  } catch (err) {
    ui.toastError(err, t('listeners.notify.deleteFailed'))
  }
}

function selectListener(id: string) {
  selectedId.value = id
  listenerEvents.value = []
  listenerSeq.value = 0
  sessions.value = []
  selectedSessionId.value = ''
  sessionEvents.value = []
  sessionSeq.value = 0
  trafficEvents.value = []
  trafficSeq.value = 0
  closeTrafficSocket()
  trafficReconnectDelay = 1000
  connectTrafficSocket(id)
  editOpen.value = false
  savingEdit.value = false
  void refreshAll(true)
}

function selectSession(id: string) {
  selectedSessionId.value = id
  sessionEvents.value = []
  sessionSeq.value = 0
  void refreshAll(true)
}

async function loadSessions(listener: ListenerInfo) {
  if (listener.transport !== 'tcp') {
    sessions.value = []
    selectedSessionId.value = ''
    return
  }
  try {
    const response = await get<{ ok: boolean; sessions: AcceptedSession[] }>(
      `/api/transport/listeners/${listener.id}/sessions`,
    )
    if (!response.ok) return
    if (selectedId.value !== listener.id) return
    sessions.value = response.sessions
    if (selectedSessionId.value &&
        !sessions.value.some((item) => item.id === selectedSessionId.value)) {
      selectedSessionId.value = ''
      sessionEvents.value = []
      sessionSeq.value = 0
    }
  } catch {
    // Polling is best-effort.
  }
}

async function pollListenerEvents(listener: ListenerInfo) {
  try {
    const response = await get<{
      ok: boolean
      listener: ListenerInfo
      events: ListenerEvent[]
      nextSeq: number
    }>(`/api/transport/listeners/${listener.id}/events?after=${listenerSeq.value}&limit=200`)
    if (!response.ok) return
    if (selectedId.value === listener.id && response.events?.length) {
      listenerEvents.value.push(...response.events)
      if (listenerEvents.value.length > 1000) {
        listenerEvents.value = listenerEvents.value.slice(-1000)
      }
      listenerSeq.value = response.events[response.events.length - 1].seq
      const last = [...response.events].reverse().find((event) => event.type === 'datagram')
      if (last?.peer && !peerHost.value) {
        const separator = last.peer.lastIndexOf(':')
        if (separator > 0) {
          peerHost.value = last.peer.slice(0, separator)
          peerPort.value = Number(last.peer.slice(separator + 1)) || 0
        }
      }
      scrollLogs()
    }
    const index = listeners.value.findIndex((item) => item.id === listener.id)
    if (index >= 0) listeners.value[index] = response.listener
  } catch {
    // Polling is best-effort.
  }
}

function clearTrafficReconnect() {
  if (trafficReconnectTimer !== undefined) {
    window.clearTimeout(trafficReconnectTimer)
    trafficReconnectTimer = undefined
  }
}

function closeTrafficSocket() {
  clearTrafficReconnect()
  if (trafficSocket) {
    const socket = trafficSocket
    trafficSocket = null
    try {
      socket.close()
    } catch {
      // Ignore sockets that are already closing.
    }
  }
  trafficLiveState.value = 'idle'
}

function scheduleTrafficReconnect(listenerId: string) {
  clearTrafficReconnect()
  if (!pageActive || listenerId !== selectedId.value) return
  const delay = trafficReconnectDelay
  trafficReconnectDelay = Math.min(trafficReconnectDelay * 2, 5000)
  trafficReconnectTimer = window.setTimeout(() => {
    trafficReconnectTimer = undefined
    if (pageActive && selectedId.value === listenerId) {
      connectTrafficSocket(listenerId)
    }
  }, delay)
}

function connectTrafficSocket(listenerId: string) {
  if (!listenerId) {
    closeTrafficSocket()
    return
  }
  if (trafficSocket && trafficSocket.url.includes(
        `/api/transport/listeners/${encodeURIComponent(listenerId)}/traffic/ws`) &&
      (trafficSocket.readyState === WebSocket.OPEN ||
       trafficSocket.readyState === WebSocket.CONNECTING)) {
    return
  }
  clearTrafficReconnect()
  if (trafficSocket) {
    const old = trafficSocket
    trafficSocket = null
    try {
      old.close()
    } catch {
      // Ignore sockets that are already closing.
    }
  }
  trafficManualClose = false
  trafficLiveState.value = 'connecting'
  const scheme = location.protocol === 'https:' ? 'wss://' : 'ws://'
  const url =
    `${scheme}${location.host}/api/transport/listeners/${encodeURIComponent(listenerId)}` +
    `/traffic/ws?after=${trafficSeq.value}`
  let socket: WebSocket
  try {
    socket = new WebSocket(url)
  } catch {
    trafficSocket = null
    trafficLiveState.value = 'closed'
    scheduleTrafficReconnect(listenerId)
    return
  }
  trafficSocket = socket
  socket.onopen = () => {
    if (trafficSocket !== socket) return
    trafficReconnectDelay = 1000
    trafficLiveState.value = 'open'
  }
  socket.onmessage = (event: MessageEvent) => {
    if (trafficSocket !== socket) return
    if (typeof event.data !== 'string') return
    let message: {
      type?: string
      event?: TrafficEvent
    }
    try {
      message = JSON.parse(event.data)
    } catch {
      return
    }
    if (!message || typeof message !== 'object') return
    if (message.type === 'traffic') {
      const incoming = message.event
      if (!incoming || typeof incoming.seq !== 'number') return
      const lastLocal = trafficEvents.value.length
        ? trafficEvents.value[trafficEvents.value.length - 1].seq
        : 0
      if (incoming.seq <= lastLocal) return
      trafficEvents.value.push(incoming)
      if (trafficEvents.value.length > 2000) {
        trafficEvents.value = trafficEvents.value.slice(-2000)
      }
      if (incoming.seq > trafficSeq.value) trafficSeq.value = incoming.seq
    } else if (message.type === 'cleared') {
      trafficEvents.value = []
      trafficSeq.value = 0
    } else if (message.type === 'hello') {
      if (trafficLiveState.value === 'connecting') trafficLiveState.value = 'open'
    } else if (message.type === 'closed') {
      trafficManualClose = true
      clearTrafficReconnect()
      trafficLiveState.value = 'closed'
    }
  }
  socket.onclose = () => {
    if (trafficSocket !== socket) return
    trafficSocket = null
    trafficLiveState.value = 'closed'
    if (!trafficManualClose) scheduleTrafficReconnect(listenerId)
  }
  socket.onerror = () => {
    if (trafficSocket !== socket) return
    if (trafficLiveState.value === 'open') trafficLiveState.value = 'closed'
  }
}

async function clearTraffic() {
  const listener = selected.value
  if (!listener) return
  clearingTraffic.value = true
  try {
    const response = await del<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}/traffic`,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.notify.clearTrafficFailed'), response.error)
      return
    }
    if (selectedId.value === listener.id) {
      trafficEvents.value = []
      trafficSeq.value = 0
    }
    ui.notify('success', t('listeners.traffic.cleared'))
  } catch (err) {
    ui.toastError(err, t('listeners.notify.clearTrafficFailed'))
  } finally {
    clearingTraffic.value = false
  }
}

async function pollSessionEvents(listener: ListenerInfo, sessionId: string) {
  try {
    const response = await get<{
      ok: boolean
      session: AcceptedSession
      events: SessionEvent[]
      nextSeq: number
    }>(
      `/api/transport/listeners/${listener.id}/sessions/${sessionId}/events?after=${sessionSeq.value}&limit=200`,
    )
    if (!response.ok) return
    if (selectedId.value === listener.id && selectedSessionId.value === sessionId && response.events?.length) {
      sessionEvents.value.push(...response.events)
      if (sessionEvents.value.length > 1000) {
        sessionEvents.value = sessionEvents.value.slice(-1000)
      }
      sessionSeq.value = response.events[response.events.length - 1].seq
      scrollLogs()
    }
    const index = sessions.value.findIndex((item) => item.id === sessionId)
    if (index >= 0) sessions.value[index] = response.session
  } catch {
    // Polling is best-effort.
  }
}

async function refreshAll(force = false) {
  if (inFlight) {
    if (force) again = true
    return
  }
  inFlight = true
  try {
    await loadListeners()
    const listener = selected.value
    if (!listener) return
    await pollListenerEvents(listener)
    if (listener.transport === 'tcp') {
      await loadSessions(listener)
      if (selectedSessionId.value) {
        await pollSessionEvents(listener, selectedSessionId.value)
      }
    }
  } finally {
    inFlight = false
    if (again) {
      again = false
      void refreshAll(true)
    }
  }
}

async function send() {
  const listener = selected.value
  if (!listener || !payload.value) return
  if (selectedForwarding.value) {
    ui.notify('warning', t('listeners.send.forwardDisabled'))
    return
  }
  if (listener.transport === 'tcp' && !selectedSession.value) {
    ui.notify('warning', t('listeners.notify.peerRequired'))
    return
  }
  if (listener.transport === 'udp' && (!peerHost.value || !peerPort.value)) {
    ui.notify('warning', t('listeners.notify.peerRequired'))
    return
  }
  sending.value = true
  try {
    const body =
      listener.transport === 'tcp'
        ? {
            sessionId: selectedSession.value?.id,
            payload: payload.value,
            encoding: encoding.value,
          }
        : {
            peerHost: peerHost.value,
            peerPort: peerPort.value,
            payload: payload.value,
            encoding: encoding.value,
          }
    const response = await post<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}/send`,
      body,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.notify.sendFailed'), response.error)
      return
    }
    await refreshAll(true)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.sendFailed'))
  } finally {
    sending.value = false
  }
}

async function closeSession(session: AcceptedSession) {
  const listener = selected.value
  if (!listener) return
  try {
    const response = await del<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${listener.id}/sessions/${session.id}`,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.notify.stopFailed'), response.error)
      return
    }
    await refreshAll(true)
  } catch (err) {
    ui.toastError(err, t('listeners.notify.stopFailed'))
  }
}

function startPolling() {
  if (timer) return
  timer = window.setInterval(() => void refreshAll(), 900)
}

function stopPolling() {
  if (timer) window.clearInterval(timer)
  timer = undefined
}

onMounted(() => {
  pageActive = true
  void loadCertificates()
  void refreshAll(true)
  startPolling()
  if (selectedId.value) connectTrafficSocket(selectedId.value)
})
onActivated(() => {
  pageActive = true
  void loadCertificates()
  void refreshAll(true)
  startPolling()
  if (selectedId.value) connectTrafficSocket(selectedId.value)
})
onDeactivated(() => {
  pageActive = false
  stopPolling()
  closeTrafficSocket()
})
onBeforeUnmount(() => {
  pageActive = false
  stopPolling()
  closeTrafficSocket()
})
</script>

<template>
  <div class="page listeners-page">
    <header class="page-head">
      <div>
        <span class="eyebrow">{{ t('listeners.eyebrow') }}</span>
        <h2>{{ t('listeners.title') }}</h2>
        <p>{{ t('listeners.lead') }}</p>
      </div>
      <span class="chip mono">{{ t('listeners.create.transport') }} TCP / UDP</span>
    </header>

    <section class="card listener-create">
      <header class="card__head">
        <div><span class="eyebrow">{{ t('listeners.create.eyebrow') }}</span><h3>{{ t('listeners.create.title') }}</h3></div>
      </header>
      <div class="form-grid">
        <label class="field">
          <span>{{ t('listeners.create.transport') }}</span>
          <select v-model="createForm.transport" class="select">
            <option value="tcp">TCP</option>
            <option value="udp">UDP</option>
          </select>
        </label>
        <label class="field field--grow">
          <span>{{ t('listeners.create.name') }}</span>
          <input v-model="createForm.name" :placeholder="t('listeners.create.namePlaceholder')" spellcheck="false" />
        </label>
        <label class="field field--grow">
          <span>{{ t('listeners.create.host') }}</span>
          <input v-model="createForm.host" class="mono" spellcheck="false" />
        </label>
        <label class="field field--port">
          <span>{{ t('listeners.create.port') }}</span>
          <input v-model.number="createForm.port" type="number" min="1" max="65535" class="mono" />
        </label>
      </div>
      <ListenerOptionsFields
        :form="createForm"
        mode="create"
        :certificates="certificates"
        :cert-loading="certLoading"
        :cert-error="certError"
        @open-tls="openTls"
      />
      <div class="form-actions listener-create__actions">
        <label class="listener-check"><input v-model="createForm.autoStart" type="checkbox" />{{ t('listeners.create.autoStart') }}</label>
        <label class="listener-check"><input v-model="createForm.startNow" type="checkbox" />{{ t('listeners.create.startNow') }}</label>
        <label class="listener-check"><input v-model="createForm.isolated" type="checkbox" />{{ t('listeners.create.isolated') }}</label>
        <button class="button button--primary" :disabled="creating" @click="createListener">
          <span v-if="creating" class="spinner" />
          <Icon v-else name="plus" :size="15" />
          {{ creating ? t('listeners.create.creating') : t('listeners.create.action') }}
        </button>
      </div>
    </section>

    <div class="listener-grid">
      <section class="card listener-list">
        <header class="card__head">
          <div><span class="eyebrow">{{ t('listeners.list.eyebrow') }}</span><h3>{{ t('listeners.list.title') }}</h3></div>
          <button class="icon-button icon-button--sm" :title="t('listeners.list.refresh')" @click="refreshAll(true)">
            <Icon name="refresh" :size="15" />
          </button>
        </header>
        <div v-if="listeners.length" class="listener-cards">
          <button
            v-for="listener in listeners"
            :key="listener.id"
            class="listener-card"
            :class="{ 'listener-card--active': listener.id === selectedId }"
            @click="selectListener(listener.id)"
          >
            <span class="session-card__dot" :class="`session-card__dot--${listener.state === 'listening' ? 'connected' : listener.state}`" />
            <span class="listener-card__body">
              <strong class="mono">{{ listener.host }}:{{ listener.port }}</strong>
              <small>
                {{ listener.transport.toUpperCase() }} · {{ stateLabel(listener.state) }}<template v-if="listener.name"> · {{ listener.name }}</template>
                <template v-if="isForwardingListener(listener)"> · → {{ listener.forwardHost }}:{{ listener.forwardPort }}</template>
              </small>
            </span>
            <span class="chip mono">{{ listener.transport }}</span>
          </button>
        </div>
        <div v-else class="session-empty">
          <Icon name="server" :size="20" />
          <span>{{ t('listeners.list.empty') }}</span>
        </div>
      </section>

      <section class="card listener-detail">
        <header class="card__head">
          <div>
            <span class="eyebrow">{{ t('listeners.events.eyebrow') }}</span>
            <h3>{{ selected ? `${selected.host}:${selected.port}` : t('listeners.list.select') }}</h3>
          </div>
          <div v-if="selected" class="listener-actions">
            <button class="button button--sm" @click="editOpen ? closeEdit() : openEdit()">
              <Icon name="edit" :size="13" />
              {{ editOpen ? t('listeners.edit.cancel') : t('listeners.edit.action') }}
            </button>
            <button
              v-if="selected.state !== 'listening'"
              class="button button--sm"
              @click="startListener(selected)"
            >{{ t('listeners.action.start') }}</button>
            <button
              v-else
              class="button button--sm"
              @click="stopListener(selected)"
            >{{ t('listeners.action.stop') }}</button>
            <button class="icon-button icon-button--sm icon-button--danger" :title="t('listeners.action.delete')" @click="deleteListener(selected)">
              <Icon name="trash" :size="14" />
            </button>
          </div>
        </header>

        <div v-if="!selected" class="session-empty session-empty--large">
          <Icon name="server" :size="24" />
          <span>{{ t('listeners.list.select') }}</span>
        </div>

        <template v-else>
          <form v-if="editOpen" class="listener-edit" @submit.prevent="updateListener">
            <div class="listener-edit__head">
              <div>
                <span class="eyebrow">{{ t('listeners.edit.eyebrow') }}</span>
                <h4>{{ t('listeners.edit.title') }}</h4>
              </div>
              <span class="chip mono">{{ selected.transport.toUpperCase() }} · {{ selected.host }}:{{ selected.port }}</span>
            </div>
            <div class="form-grid">
              <label class="field field--grow">
                <span>{{ t('listeners.create.name') }}</span>
                <input v-model="editForm.name" :placeholder="t('listeners.create.namePlaceholder')" spellcheck="false" />
              </label>
              <div class="listener-edit__checks">
                <label class="listener-check"><input v-model="editForm.autoStart" type="checkbox" />{{ t('listeners.create.autoStart') }}</label>
                <label class="listener-check"><input v-model="editForm.isolated" type="checkbox" />{{ t('listeners.create.isolated') }}</label>
              </div>
            </div>
            <p class="muted listener-options__hint">{{ t('listeners.edit.readonly') }}</p>
            <ListenerOptionsFields
              :form="editForm"
              mode="edit"
              :certificates="certificates"
              :cert-loading="certLoading"
              :cert-error="certError"
              :has-cert-key="selected.hasCertKey ?? false"
              :capture-bytes="selected.captureBytes ?? 0"
              :limit-bytes="selected.cacheLimitBytes"
              @open-tls="openTls"
            />
            <div class="form-actions listener-edit__actions">
              <span class="muted">{{ t('listeners.edit.hint') }}</span>
              <div class="listener-edit__buttons">
                <button type="button" class="button button--sm" @click="closeEdit">{{ t('listeners.edit.cancel') }}</button>
                <button type="submit" class="button button--primary button--sm" :disabled="savingEdit">
                  <span v-if="savingEdit" class="spinner spinner--sm" />
                  <Icon v-else name="check" :size="14" />
                  {{ savingEdit ? t('listeners.edit.saving') : t('listeners.edit.save') }}
                </button>
              </div>
            </div>
          </form>

          <div class="listener-facts">
            <div><span>{{ t('listeners.facts.sessions') }}</span><strong>{{ selected.sessionCount ?? 0 }}</strong></div>
            <div><span>{{ t('listeners.facts.active') }}</span><strong>{{ selected.activeSessions ?? 0 }}</strong></div>
            <div><span>{{ t('listeners.facts.datagrams') }}</span><strong>{{ selected.datagrams ?? 0 }}</strong></div>
            <div><span>{{ t('listeners.facts.autoStart') }}</span><strong>{{ selected.autoStart ? t('listeners.facts.yes') : t('listeners.facts.no') }}</strong></div>
            <div><span>{{ t('listeners.facts.lastPeer') }}</span><strong class="mono">{{ selected.lastPeer || '—' }}</strong></div>
            <div><span>{{ t('listeners.facts.startedAt') }}</span><strong class="mono">{{ formatTime(selected.startedAt) }}</strong></div>
          </div>

          <div class="listener-config-strip">
            <div>
              <span>{{ t('listeners.facts.forward') }}</span>
              <strong class="mono">
                {{ selectedForwarding ? `${selected.forwardHost}:${selected.forwardPort}` : t('listeners.forward.none') }}
              </strong>
            </div>
            <div><span>{{ t('listeners.facts.sniff') }}</span><strong>{{ selected.sniff ? t('listeners.facts.yes') : t('listeners.facts.no') }}</strong></div>
            <div><span>{{ t('listeners.facts.intercept') }}</span><strong>{{ interceptLabel(selected.intercept) }}</strong></div>
            <div>
              <span>{{ t('listeners.facts.certificate') }}</span>
              <strong>{{ selected.hasCertKey ? t('listeners.cert.hasCertKey') : t('listeners.cert.noCertKey') }}</strong>
            </div>
            <div><span>{{ t('listeners.facts.received') }}</span><strong class="mono">{{ formatBytes(selected.receivedBytes ?? 0) }}</strong></div>
            <div><span>{{ t('listeners.facts.sent') }}</span><strong class="mono">{{ formatBytes(selected.sentBytes ?? 0) }}</strong></div>
            <div class="listener-config-strip__wide">
              <span>{{ t('listeners.facts.captureCache') }}</span>
              <strong class="mono">
                {{ formatBytes(selected.captureBytes ?? 0) }} / {{ formatBytes(selected.cacheLimitBytes ?? 0) }}
                · {{ selected.captureCount ?? 0 }}
              </strong>
              <div class="listener-cache-bar"><span :style="{ width: `${selectedCachePercent}%` }" /></div>
            </div>
          </div>

          <div v-if="selected.error" class="inline-alert inline-alert--danger"><Icon name="alert" :size="16" />{{ selected.error }}</div>

          <div ref="eventLog" class="session-events listener-events">
            <div v-for="event in listenerEvents" :key="event.seq" class="session-event" :class="`session-event--${event.type}`">
              <span class="session-event__seq mono">{{ event.seq }}</span>
              <span class="session-event__type">{{ eventLabel(event.type) }}</span>
              <span class="session-event__body mono">{{ eventText(event) }}</span>
              <span class="session-event__time mono">{{ formatTime(event.at) }}</span>
            </div>
            <div v-if="!listenerEvents.length" class="session-empty"><span>{{ t('listeners.events.empty') }}</span></div>
          </div>

          <template v-if="selected.transport === 'tcp'">
            <div class="listener-sessions">
              <div class="listener-sessions__head">
                <span class="eyebrow">{{ t('listeners.sessions.eyebrow') }}</span>
                <strong>{{ t('listeners.sessions.title') }}</strong>
              </div>
              <div v-if="sessions.length" class="listener-session-list">
                <button
                  v-for="session in sessions"
                  :key="session.id"
                  class="listener-session"
                  :class="{ 'listener-session--active': session.id === selectedSessionId }"
                  @click="selectSession(session.id)"
                >
                  <span class="session-card__dot" :class="`session-card__dot--${session.state === 'connected' ? 'connected' : session.state}`" />
                  <span class="mono">{{ session.peer }}</span>
                  <span class="muted">{{ sessionStateLabel(session.state) }} · {{ formatBytes(session.sentBytes) }} ↑ / {{ formatBytes(session.receivedBytes) }} ↓</span>
                </button>
              </div>
              <div v-else class="session-empty"><span>{{ t('listeners.sessions.empty') }}</span></div>
            </div>

            <template v-if="selectedSession">
              <div ref="sessionLog" class="session-events listener-session-events">
                <div v-for="event in sessionEvents" :key="event.seq" class="session-event" :class="`session-event--${event.type}`">
                  <span class="session-event__seq mono">{{ event.seq }}</span>
                  <span class="session-event__type">{{ sessionEventLabel(event.type) }}</span>
                  <span class="session-event__body mono">{{ sessionEventText(event) }}</span>
                  <span class="session-event__time mono">{{ formatTime(event.at) }}</span>
                </div>
              </div>
              <div v-if="selectedForwarding" class="session-send listener-send listener-send--disabled">
                <span class="muted">{{ t('listeners.send.forwardDisabled') }}</span>
                <button class="icon-button icon-button--sm icon-button--danger" :title="t('listeners.action.closeSession')" @click="closeSession(selectedSession)">
                  <Icon name="close" :size="14" />
                </button>
              </div>
              <div v-else class="session-send listener-send">
                <div class="session-send__row">
                  <select v-model="encoding" class="select">
                    <option value="text">{{ t('listeners.send.text') }}</option>
                    <option value="hex">{{ t('listeners.send.hex') }}</option>
                  </select>
                  <input
                    v-model="payload"
                    class="mono"
                    :placeholder="t('listeners.send.payloadPlaceholder')"
                    spellcheck="false"
                    @keydown.enter.exact.prevent="send"
                  />
                  <button class="button button--primary" :disabled="sending || !payload" @click="send">
                    <span v-if="sending" class="spinner" />
                    <Icon v-else name="send" :size="15" />
                    {{ t('listeners.send.action') }}
                  </button>
                  <button class="icon-button icon-button--sm icon-button--danger" :title="t('listeners.action.closeSession')" @click="closeSession(selectedSession)">
                    <Icon name="close" :size="14" />
                  </button>
                </div>
                <span class="muted">{{ t('listeners.send.sessionHint') }}</span>
              </div>
            </template>
          </template>

          <div v-else-if="selectedForwarding" class="session-send listener-send listener-send--disabled">
            <span class="muted">{{ t('listeners.send.forwardDisabled') }}</span>
          </div>
          <div v-else class="session-send listener-send">
            <div class="session-send__row">
              <input v-model="peerHost" class="mono listener-peer-host" :placeholder="t('listeners.send.peerHost')" spellcheck="false" />
              <input v-model.number="peerPort" type="number" min="1" max="65535" class="mono listener-peer-port" :placeholder="t('listeners.send.peerPort')" />
              <select v-model="encoding" class="select">
                <option value="text">{{ t('listeners.send.text') }}</option>
                <option value="hex">{{ t('listeners.send.hex') }}</option>
              </select>
              <input
                v-model="payload"
                class="mono"
                :placeholder="t('listeners.send.payloadPlaceholder')"
                spellcheck="false"
                @keydown.enter.exact.prevent="send"
              />
              <button class="button button--primary" :disabled="sending || !payload" @click="send">
                <span v-if="sending" class="spinner" />
                <Icon v-else name="send" :size="15" />
                {{ t('listeners.send.action') }}
              </button>
            </div>
            <span class="muted">{{ t('listeners.send.udpHint') }}</span>
          </div>
        </template>
      </section>
    </div>

    <template v-if="selected">
      <ListenerTrafficPanel
        :listener-id="selected.id"
        :listener-name="selected.name"
        :forwarding="selectedForwarding"
        :events="trafficEvents"
        :received-bytes="selected.receivedBytes ?? 0"
        :sent-bytes="selected.sentBytes ?? 0"
        :clearing="clearingTraffic"
        :live-state="trafficLiveState"
        @clear="clearTraffic"
      />
      <ListenerCapturePanel
        :key="selected.id"
        :listener-id="selected.id"
        :forwarding="selectedForwarding"
        :sniff="Boolean(selected.sniff)"
        :cache-limit-bytes="selected.cacheLimitBytes"
      />
    </template>
  </div>
</template>
