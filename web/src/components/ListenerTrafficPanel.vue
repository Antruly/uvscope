<script setup lang="ts">
import { computed, nextTick, onMounted, ref, watch } from 'vue'
import Icon from './Icon.vue'
import { get } from '../api'
import { formatBytes, payloadAscii, payloadHex, payloadLength, type BinaryPayload } from '../lib/binary'
import { copyText } from '../lib/clipboard'
import { downloadText } from '../lib/download'
import type { TrafficEvent } from '../lib/listeners'
import {
  formatTrafficExport,
  trafficExportFilename,
  type TrafficExportFormat,
  type TrafficExportScope,
} from '../lib/traffic'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'

defineOptions({ name: 'ListenerTrafficPanel' })

const props = withDefaults(
  defineProps<{
    listenerId: string
    listenerName?: string
    forwarding: boolean
    events: TrafficEvent[]
    receivedBytes?: number
    sentBytes?: number
    clearing?: boolean
    liveState?: 'idle' | 'connecting' | 'open' | 'closed'
  }>(),
  { listenerName: '', receivedBytes: 0, sentBytes: 0, clearing: false, liveState: 'idle' },
)

const emit = defineEmits<{ clear: [] }>()

const i18n = useI18nStore()
const t = i18n.t
const ui = useUiStore()

const EXPORT_PAGE_LIMIT = 500
const EXPORT_EVENT_LIMIT = 20000

const liveLabel = computed(() => {
  if (props.liveState === 'open') return t('listeners.traffic.liveConnected')
  if (props.liveState === 'connecting') return t('listeners.traffic.liveConnecting')
  if (props.liveState === 'closed') return t('listeners.traffic.liveDisconnected')
  return ''
})
const liveTone = computed(() => {
  if (props.liveState === 'open') return 'chip--success'
  if (props.liveState === 'connecting') return 'chip--warn'
  if (props.liveState === 'closed') return ''
  return ''
})

const displayMode = ref<'ascii' | 'hex'>('ascii')
const exportFormat = ref<TrafficExportFormat>('ascii')
const exporting = ref<'' | TrafficExportScope>('')
const logEl = ref<HTMLElement | null>(null)
const atBottom = ref(true)

function directionLabel(direction: string) {
  if (direction === 's2c') return `s2c · ${t('listeners.traffic.direction.s2c')}`
  return `c2s · ${t('listeners.traffic.direction.c2s')}`
}

function shortSession(value: string) {
  if (!value) return '—'
  return value.length > 8 ? `${value.slice(0, 8)}…` : value
}

function formatTime(value?: string) {
  if (!value) return '—'
  return new Date(value).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' })
}

function payloadText(payload?: BinaryPayload) {
  return displayMode.value === 'hex' ? payloadHex(payload) : payloadAscii(payload)
}

function payloadTruncated(payload?: BinaryPayload) {
  return Boolean(payload?.truncated)
}

function safeLength(payload?: BinaryPayload) {
  if (!payload) return 0
  if (typeof payload.length === 'number') return payload.length
  return payloadLength(payload)
}

async function copyEvent(event: TrafficEvent) {
  try {
    const value = displayMode.value === 'hex' ? payloadHex(event.payload) : payloadAscii(event.payload)
    const ok = await copyText(value)
    if (ok) ui.notify('success', t('listeners.traffic.copied'))
    else ui.notify('error', t('listeners.traffic.copyFailed'))
  } catch {
    ui.notify('error', t('listeners.traffic.copyFailed'))
  }
}

interface TrafficResponse {
  ok: boolean
  events?: TrafficEvent[]
  firstSeq?: number
  nextSeq?: number
  error?: string
}

async function fetchAllTraffic(): Promise<TrafficEvent[]> {
  const collected: TrafficEvent[] = []
  let after = 0
  while (collected.length < EXPORT_EVENT_LIMIT) {
    const response = await get<TrafficResponse>(
      `/api/transport/listeners/${encodeURIComponent(props.listenerId)}` +
        `/traffic?after=${after}&limit=${EXPORT_PAGE_LIMIT}`,
    )
    if (!response.ok) throw new Error(response.error || 'request failed')
    const page = response.events ?? []
    if (!page.length) break
    collected.push(...page)
    const last = page[page.length - 1]
    if (page.length < EXPORT_PAGE_LIMIT) break
    if (!last || !(last.seq > after)) break
    after = last.seq
  }
  return collected.slice(0, EXPORT_EVENT_LIMIT)
}

async function exportTraffic(scope: TrafficExportScope) {
  if (exporting.value) return
  exporting.value = scope
  try {
    const events = scope === 'screen' ? props.events : await fetchAllTraffic()
    if (!events.length) {
      ui.notify('info', t('listeners.traffic.emptyExport'))
      return
    }
    const format = exportFormat.value
    const content = formatTrafficExport(events, {
      listenerId: props.listenerId,
      listenerName: props.listenerName,
      scope,
      format,
    })
    const filename = trafficExportFilename(props.listenerId, scope, format)
    downloadText(filename, content)
    ui.notify('success', t('listeners.traffic.exported'), filename)
  } catch (err) {
    ui.toastError(err, t('listeners.traffic.exportFailed'))
  } finally {
    exporting.value = ''
  }
}

const lastSeq = computed(() => props.events[props.events.length - 1]?.seq ?? 0)

function scrollToBottom() {
  void nextTick(() => {
    if (logEl.value) logEl.value.scrollTop = logEl.value.scrollHeight
    atBottom.value = true
  })
}

function onScroll() {
  const element = logEl.value
  if (!element) return
  atBottom.value = element.scrollHeight - element.scrollTop - element.clientHeight < 32
}

watch(lastSeq, (next, previous) => {
  if (next > previous && atBottom.value) scrollToBottom()
})

watch(
  () => props.events.length,
  (next, previous) => {
    if (next < previous) atBottom.value = true
  },
)

onMounted(() => {
  scrollToBottom()
})
</script>

<template>
  <section class="card listener-traffic">
    <header class="card__head">
      <div>
        <span class="eyebrow">{{ t('listeners.traffic.eyebrow') }}</span>
        <h3>{{ t('listeners.traffic.title') }}</h3>
      </div>
      <div class="card__tools listener-traffic__tools">
        <span v-if="liveLabel" class="chip" :class="liveTone">
          <i
            class="status-dot"
            :class="{
              'status-dot--warn': liveState === 'connecting',
              'status-dot--bad': liveState === 'closed',
            }"
          />{{ liveLabel }}
        </span>
        <span class="chip">{{ t('listeners.traffic.count', { count: events.length }) }}</span>
        <span class="chip mono">↓ {{ formatBytes(receivedBytes) }} / ↑ {{ formatBytes(sentBytes) }}</span>
        <div class="segmented" role="group" :aria-label="t('listeners.traffic.title')">
          <button
            type="button"
            :class="{ active: displayMode === 'ascii' }"
            @click="displayMode = 'ascii'"
          >{{ t('listeners.traffic.ascii') }}</button>
          <button
            type="button"
            :class="{ active: displayMode === 'hex' }"
            @click="displayMode = 'hex'"
          >{{ t('listeners.traffic.hex') }}</button>
        </div>
        <div class="listener-traffic__export">
          <select
            v-model="exportFormat"
            class="select listener-traffic__format"
            :title="t('listeners.traffic.exportFormat')"
            :aria-label="t('listeners.traffic.exportFormat')"
            :disabled="exporting !== ''"
          >
            <option value="ascii">{{ t('listeners.traffic.ascii') }}</option>
            <option value="hex">{{ t('listeners.traffic.hex') }}</option>
          </select>
          <button
            type="button"
            class="button button--sm"
            :disabled="exporting !== ''"
            @click="exportTraffic('all')"
          >
            <span v-if="exporting === 'all'" class="spinner spinner--sm" />
            <Icon v-else name="download" :size="13" />
            {{ t('listeners.traffic.exportAll') }}
          </button>
          <button
            type="button"
            class="button button--sm"
            :disabled="exporting !== ''"
            @click="exportTraffic('screen')"
          >
            <span v-if="exporting === 'screen'" class="spinner spinner--sm" />
            <Icon v-else name="download" :size="13" />
            {{ t('listeners.traffic.exportScreen') }}
          </button>
        </div>
        <button class="button button--sm" :disabled="clearing || !events.length" @click="emit('clear')">
          <span v-if="clearing" class="spinner spinner--sm" />
          <Icon v-else name="trash" :size="13" />
          {{ t('listeners.traffic.clear') }}
        </button>
      </div>
    </header>

    <div ref="logEl" class="listener-traffic__log" @scroll.passive="onScroll">
      <div
        v-for="event in events"
        :key="event.seq"
        class="traffic-event"
        :class="`traffic-event--${event.direction}`"
      >
        <div class="traffic-event__meta">
          <span class="traffic-event__seq mono">#{{ event.seq }}</span>
          <span class="traffic-direction">{{ directionLabel(event.direction) }}</span>
          <span class="traffic-event__time mono">{{ formatTime(event.at) }}</span>
          <span class="traffic-event__session mono" :title="event.sessionId">{{ shortSession(event.sessionId) }}</span>
          <span class="traffic-event__bytes mono">{{ formatBytes(safeLength(event.payload)) }}</span>
          <button
            type="button"
            class="icon-button icon-button--sm traffic-event__copy"
            :title="t('listeners.traffic.copy')"
            :aria-label="t('listeners.traffic.copy')"
            @click.stop="copyEvent(event)"
          >
            <Icon name="copy" :size="12" />
          </button>
        </div>
        <div class="traffic-event__payload mono">
          <template v-if="payloadText(event.payload)">{{ payloadText(event.payload) }}</template>
          <span v-else class="muted">—</span>
          <span v-if="payloadTruncated(event.payload)" class="traffic-event__truncated">
            {{ t('listeners.traffic.truncated', { length: safeLength(event.payload) }) }}
          </span>
        </div>
      </div>
      <div v-if="!events.length" class="session-empty">
        <span>{{ forwarding ? t('listeners.traffic.emptyForward') : t('listeners.traffic.emptyNoForward') }}</span>
      </div>
    </div>
  </section>
</template>
