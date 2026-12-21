<script setup lang="ts">
import { computed, nextTick, onMounted, ref, watch } from 'vue'
import Icon from './Icon.vue'
import { formatBytes, payloadAscii, payloadHex, payloadLength, type BinaryPayload } from '../lib/binary'
import type { TrafficEvent } from '../lib/listeners'
import { useI18nStore } from '../stores/i18n'

defineOptions({ name: 'ListenerTrafficPanel' })

const props = withDefaults(
  defineProps<{
    forwarding: boolean
    events: TrafficEvent[]
    receivedBytes?: number
    sentBytes?: number
    clearing?: boolean
  }>(),
  { receivedBytes: 0, sentBytes: 0, clearing: false },
)

const emit = defineEmits<{ clear: [] }>()

const i18n = useI18nStore()
const t = i18n.t

const displayMode = ref<'ascii' | 'hex'>('ascii')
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
