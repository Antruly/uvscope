<script setup lang="ts">
import { computed } from 'vue'
import BinaryPayloadView from './BinaryPayloadView.vue'
import Icon from './Icon.vue'
import { formatBytes } from '../lib/binary'
import type { CaptureRecord } from '../lib/listeners'
import { useI18nStore } from '../stores/i18n'

defineOptions({ name: 'ListenerCaptureDetail' })

const props = withDefaults(
  defineProps<{
    capture: CaptureRecord
    categoryLabel: string
    copying?: boolean
    exporting?: '' | 'json' | 'text'
  }>(),
  { copying: false, exporting: '' },
)

const emit = defineEmits<{
  copy: []
  copySql: [value: string]
  export: [format: 'json' | 'text']
}>()

const i18n = useI18nStore()
const t = i18n.t

const isHttp = computed(
  () => props.capture.category === 'plain-http' || props.capture.category === 'https',
)
const isMysql = computed(
  () => props.capture.category === 'plain-mysql' || props.capture.category === 'mysql-tls',
)

const hasRequestHeaders = computed(() => props.capture.requestHeaders !== undefined)
const hasResponseHeaders = computed(() => props.capture.responseHeaders !== undefined)

function formatTime(value?: string) {
  if (!value) return '—'
  return new Date(value).toLocaleString([], {
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
    year: 'numeric',
    month: '2-digit',
    day: '2-digit',
  })
}

function durationText(value?: number) {
  if (value === undefined) return '—'
  return `${value} ms`
}

function bytesText(value?: number) {
  if (value === undefined) return '—'
  return formatBytes(value)
}
</script>

<template>
  <div class="capture-detail">
    <div class="capture-detail__head">
      <div class="capture-detail__title">
        <span class="chip chip--accent">{{ categoryLabel }}</span>
        <strong class="mono">{{ capture.summary || capture.id }}</strong>
      </div>
      <div class="card__tools">
        <button class="button button--sm" :disabled="copying" @click="emit('copy')">
          <span v-if="copying" class="spinner spinner--sm" />
          <Icon v-else name="copy" :size="13" />
          {{ t('listeners.captures.copy') }}
        </button>
        <button class="button button--sm" :disabled="exporting !== ''" @click="emit('export', 'json')">
          <span v-if="exporting === 'json'" class="spinner spinner--sm" />
          <Icon v-else name="download" :size="13" />
          {{ t('listeners.captures.export') }}
        </button>
        <button class="button button--sm" :disabled="exporting !== ''" @click="emit('export', 'text')">
          <span v-if="exporting === 'text'" class="spinner spinner--sm" />
          <Icon v-else name="download" :size="13" />
          {{ t('listeners.captures.exportText') }}
        </button>
      </div>
    </div>

    <div class="capture-meta">
      <div><span>{{ t('listeners.captures.fields.category') }}</span><strong>{{ categoryLabel }}</strong></div>
      <div><span>{{ t('listeners.captures.fields.seq') }}</span><strong class="mono">#{{ capture.seq }}</strong></div>
      <div><span>{{ t('listeners.captures.fields.at') }}</span><strong class="mono">{{ formatTime(capture.at) }}</strong></div>
      <div><span>{{ t('listeners.captures.fields.sessionId') }}</span><strong class="mono">{{ capture.sessionId || '—' }}</strong></div>
      <div><span>{{ t('listeners.captures.fields.bytes') }}</span><strong class="mono">{{ bytesText(capture.bytes) }}</strong></div>
      <div><span>{{ t('listeners.captures.fields.truncated') }}</span><strong>{{ capture.truncated ? t('listeners.facts.yes') : t('listeners.facts.no') }}</strong></div>
      <div class="capture-meta__wide"><span>{{ t('listeners.captures.fields.id') }}</span><strong class="mono">{{ capture.id }}</strong></div>
    </div>

    <template v-if="isHttp">
      <div class="capture-meta">
        <div v-if="capture.method !== undefined"><span>{{ t('listeners.captures.fields.method') }}</span><strong class="mono">{{ capture.method }}</strong></div>
        <div v-if="capture.status !== undefined"><span>{{ t('listeners.captures.fields.status') }}</span><strong class="mono">{{ capture.status }}</strong></div>
        <div v-if="capture.host !== undefined"><span>{{ t('listeners.captures.fields.host') }}</span><strong class="mono">{{ capture.host || '—' }}</strong></div>
        <div v-if="capture.path !== undefined"><span>{{ t('listeners.captures.fields.path') }}</span><strong class="mono">{{ capture.path }}</strong></div>
        <div v-if="capture.contentType !== undefined"><span>{{ t('listeners.captures.fields.contentType') }}</span><strong class="mono">{{ capture.contentType || '—' }}</strong></div>
        <div v-if="capture.durationMs !== undefined"><span>{{ t('listeners.captures.fields.durationMs') }}</span><strong class="mono">{{ durationText(capture.durationMs) }}</strong></div>
        <div v-if="capture.startedAt !== undefined"><span>{{ t('listeners.captures.fields.startedAt') }}</span><strong class="mono">{{ formatTime(capture.startedAt) }}</strong></div>
        <div v-if="capture.requestBytes !== undefined"><span>{{ t('listeners.captures.fields.requestBytes') }}</span><strong class="mono">{{ bytesText(capture.requestBytes) }}</strong></div>
        <div v-if="capture.responseBytes !== undefined"><span>{{ t('listeners.captures.fields.responseBytes') }}</span><strong class="mono">{{ bytesText(capture.responseBytes) }}</strong></div>
        <div v-if="capture.url !== undefined" class="capture-meta__wide">
          <span>{{ t('listeners.captures.fields.url') }}</span>
          <strong class="mono capture-break">{{ capture.url }}</strong>
        </div>
      </div>

      <section v-if="hasRequestHeaders" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.requestHeaders') }}</span>
          <span class="mono">{{ capture.requestHeaders?.length ?? 0 }}</span>
        </div>
        <div v-if="capture.requestHeaders?.length" class="capture-headers">
          <div v-for="(header, index) in capture.requestHeaders" :key="index" class="capture-header-row">
            <span class="mono">{{ header.name }}</span>
            <span class="mono">{{ header.value }}</span>
          </div>
        </div>
        <p v-else class="muted capture-empty-note">{{ t('listeners.captures.fields.noHeaders') }}</p>
      </section>

      <section v-if="capture.requestBody !== undefined" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.requestBody') }}</span>
        </div>
        <BinaryPayloadView :payload="capture.requestBody" />
      </section>

      <section v-if="hasResponseHeaders" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.responseHeaders') }}</span>
          <span class="mono">{{ capture.responseHeaders?.length ?? 0 }}</span>
        </div>
        <div v-if="capture.responseHeaders?.length" class="capture-headers">
          <div v-for="(header, index) in capture.responseHeaders" :key="index" class="capture-header-row">
            <span class="mono">{{ header.name }}</span>
            <span class="mono">{{ header.value }}</span>
          </div>
        </div>
        <p v-else class="muted capture-empty-note">{{ t('listeners.captures.fields.noHeaders') }}</p>
      </section>

      <section v-if="capture.responseBody !== undefined" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.responseBody') }}</span>
        </div>
        <BinaryPayloadView :payload="capture.responseBody" />
      </section>
    </template>

    <template v-else-if="isMysql">
      <div class="capture-meta">
        <div v-if="capture.command !== undefined"><span>{{ t('listeners.captures.fields.command') }}</span><strong class="mono">{{ capture.command }}</strong></div>
        <div v-if="capture.database"><span>{{ t('listeners.captures.fields.database') }}</span><strong class="mono">{{ capture.database }}</strong></div>
        <div v-if="capture.ok !== undefined">
          <span>{{ t('listeners.captures.fields.ok') }}</span>
          <strong>
            <span class="status-pill" :class="capture.ok ? 'status-pill--ok' : 'status-pill--bad'">
              {{ capture.ok ? t('listeners.captures.fields.okTrue') : t('listeners.captures.fields.okFalse') }}
            </span>
          </strong>
        </div>
        <div v-if="capture.durationMs !== undefined"><span>{{ t('listeners.captures.fields.durationMs') }}</span><strong class="mono">{{ durationText(capture.durationMs) }}</strong></div>
        <div v-if="capture.affectedRows !== undefined"><span>{{ t('listeners.captures.fields.affectedRows') }}</span><strong class="mono">{{ capture.affectedRows }}</strong></div>
        <div v-if="capture.lastInsertId !== undefined"><span>{{ t('listeners.captures.fields.lastInsertId') }}</span><strong class="mono">{{ capture.lastInsertId }}</strong></div>
        <div v-if="capture.warnings !== undefined"><span>{{ t('listeners.captures.fields.warnings') }}</span><strong class="mono">{{ capture.warnings }}</strong></div>
        <div v-if="capture.rowCount !== undefined"><span>{{ t('listeners.captures.fields.rowCount') }}</span><strong class="mono">{{ capture.rowCount }}</strong></div>
        <div v-if="capture.columnCount !== undefined"><span>{{ t('listeners.captures.fields.columnCount') }}</span><strong class="mono">{{ capture.columnCount }}</strong></div>
        <div v-if="capture.errorCode !== undefined"><span>{{ t('listeners.captures.fields.errorCode') }}</span><strong class="mono">{{ capture.errorCode }}</strong></div>
        <div v-if="capture.requestBytes !== undefined"><span>{{ t('listeners.captures.fields.requestBytes') }}</span><strong class="mono">{{ bytesText(capture.requestBytes) }}</strong></div>
        <div v-if="capture.responseBytes !== undefined"><span>{{ t('listeners.captures.fields.responseBytes') }}</span><strong class="mono">{{ bytesText(capture.responseBytes) }}</strong></div>
        <div v-if="capture.errorMessage" class="capture-meta__wide">
          <span>{{ t('listeners.captures.fields.errorMessage') }}</span>
          <strong class="mono capture-break">{{ capture.errorMessage }}</strong>
        </div>
      </div>

      <section v-if="capture.sql !== undefined" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.sql') }}</span>
          <span class="capture-section__actions">
            <span v-if="capture.truncated" class="chip chip--warn">{{ t('listeners.captures.fields.truncated') }}</span>
            <button
              type="button"
              class="button button--sm capture-section__copy"
              :disabled="!capture.sql"
              :title="t('listeners.captures.copySql')"
              :aria-label="t('listeners.captures.copySql')"
              @click="emit('copySql', capture.sql || '')"
            >
              <Icon name="copy" :size="13" />
              {{ t('listeners.captures.copySql') }}
            </button>
          </span>
        </div>
        <pre class="capture-sql mono">{{ capture.sql || '—' }}</pre>
      </section>

      <section v-if="capture.columns !== undefined" class="capture-section">
        <div class="capture-section__head">
          <span>{{ t('listeners.captures.fields.columns') }}</span>
          <span class="mono">{{ capture.columns.length }}</span>
        </div>
        <div v-if="capture.columns.length" class="chip-row">
          <span v-for="column in capture.columns" :key="column" class="chip mono">{{ column }}</span>
        </div>
        <p v-else class="muted capture-empty-note">{{ t('listeners.captures.fields.noColumns') }}</p>
      </section>
    </template>

    <pre v-else class="capture-sql mono">{{ JSON.stringify(capture, null, 2) }}</pre>
  </div>
</template>
