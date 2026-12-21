<script setup lang="ts">
import { computed, onActivated, onBeforeUnmount, onDeactivated, onMounted, ref, watch } from 'vue'
import Icon from './Icon.vue'
import ListenerCaptureDetail from './ListenerCaptureDetail.vue'
import { get, del, errorMessage } from '../api'
import { formatBytes } from '../lib/binary'
import { copyText } from '../lib/clipboard'
import { downloadBlob } from '../lib/download'
import {
  CACHE_LIMIT_DEFAULT_BYTES,
  type CaptureListResponse,
  type CaptureRecord,
} from '../lib/listeners'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'

defineOptions({ name: 'ListenerCapturePanel' })

type CategoryFilter = 'all' | 'https' | 'mysql-tls' | 'plain-http' | 'plain-mysql'

const props = withDefaults(
  defineProps<{
    listenerId: string
    forwarding: boolean
    sniff: boolean
    cacheLimitBytes?: number
  }>(),
  { cacheLimitBytes: CACHE_LIMIT_DEFAULT_BYTES },
)

const i18n = useI18nStore()
const t = i18n.t
const ui = useUiStore()

const category = ref<CategoryFilter>('all')
const searchInput = ref('')
const appliedQuery = ref('')
const captures = ref<CaptureRecord[]>([])
const total = ref(0)
const totalBytes = ref(0)
const limitBytes = ref(props.cacheLimitBytes || CACHE_LIMIT_DEFAULT_BYTES)
const categories = ref<Record<string, number>>({
  https: 0,
  'mysql-tls': 0,
  'plain-http': 0,
  'plain-mysql': 0,
})
const loading = ref(false)
const refreshing = ref(false)
const listError = ref('')

const selectedId = ref('')
const detail = ref<CaptureRecord | null>(null)
const detailLoading = ref(false)
const detailError = ref('')
const copying = ref(false)
const copyingId = ref('')
const exporting = ref<'' | 'json' | 'text'>('')
const clearing = ref(false)

let timer: number | undefined
let searchTimer: number | undefined
let requestSeq = 0
let detailSeq = 0
let pollBusy = false

const allCount = computed(
  () =>
    (categories.value.https ?? 0) +
    (categories.value['mysql-tls'] ?? 0) +
    (categories.value['plain-http'] ?? 0) +
    (categories.value['plain-mysql'] ?? 0),
)

const tabs = computed(() => [
  { value: 'all' as CategoryFilter, label: t('listeners.captures.all'), count: allCount.value },
  { value: 'https' as CategoryFilter, label: t('listeners.captures.category.https'), count: categories.value.https ?? 0 },
  { value: 'mysql-tls' as CategoryFilter, label: t('listeners.captures.category.mysql-tls'), count: categories.value['mysql-tls'] ?? 0 },
  { value: 'plain-http' as CategoryFilter, label: t('listeners.captures.category.plain-http'), count: categories.value['plain-http'] ?? 0 },
  { value: 'plain-mysql' as CategoryFilter, label: t('listeners.captures.category.plain-mysql'), count: categories.value['plain-mysql'] ?? 0 },
])

const emptyHint = computed(() => {
  if (!props.sniff) return t('listeners.captures.emptyNoSniff')
  if (!props.forwarding) return t('listeners.captures.emptyNoForward')
  if (category.value !== 'all' || appliedQuery.value) return t('listeners.captures.empty')
  return t('listeners.captures.emptyIdle')
})

function categoryLabel(value: string) {
  switch (value) {
    case 'https':
      return t('listeners.captures.category.https')
    case 'mysql-tls':
      return t('listeners.captures.category.mysql-tls')
    case 'plain-http':
      return t('listeners.captures.category.plain-http')
    case 'plain-mysql':
      return t('listeners.captures.category.plain-mysql')
    default:
      return value
  }
}

function shortSession(value?: string) {
  if (!value) return '—'
  return value.length > 8 ? `${value.slice(0, 8)}…` : value
}

function formatTime(value?: string) {
  if (!value) return '—'
  return new Date(value).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' })
}

function buildUrl() {
  const params = new URLSearchParams()
  if (category.value !== 'all') params.set('category', category.value)
  if (appliedQuery.value) params.set('q', appliedQuery.value)
  params.set('limit', '100')
  params.set('offset', '0')
  return `/api/transport/listeners/${encodeURIComponent(props.listenerId)}/captures?${params.toString()}`
}

async function refresh(showLoading = false) {
  const requestId = ++requestSeq
  if (showLoading) {
    loading.value = true
    listError.value = ''
  } else {
    refreshing.value = true
  }
  try {
    const response = await get<CaptureListResponse>(buildUrl())
    if (requestId !== requestSeq) return
    if (!response.ok) {
      listError.value = response.error || t('listeners.captures.listError')
      return
    }
    captures.value = response.captures ?? []
    total.value = response.total ?? captures.value.length
    totalBytes.value = response.totalBytes ?? 0
    limitBytes.value = response.limitBytes ?? props.cacheLimitBytes ?? CACHE_LIMIT_DEFAULT_BYTES
    categories.value = {
      https: 0,
      'mysql-tls': 0,
      'plain-http': 0,
      'plain-mysql': 0,
      ...(response.categories ?? {}),
    }
    listError.value = ''
  } catch (err) {
    if (requestId === requestSeq) listError.value = errorMessage(err)
  } finally {
    if (requestId === requestSeq) {
      loading.value = false
      refreshing.value = false
    }
  }
}

function setCategory(next: CategoryFilter) {
  if (category.value === next) return
  category.value = next
  void refresh(true)
}

function applySearch() {
  if (searchTimer) {
    window.clearTimeout(searchTimer)
    searchTimer = undefined
  }
  appliedQuery.value = searchInput.value.trim()
  void refresh(true)
}

function onSearchInput() {
  if (searchTimer) window.clearTimeout(searchTimer)
  searchTimer = window.setTimeout(() => {
    searchTimer = undefined
    appliedQuery.value = searchInput.value.trim()
    void refresh(true)
  }, 350)
}

function clearSearch() {
  if (searchTimer) {
    window.clearTimeout(searchTimer)
    searchTimer = undefined
  }
  searchInput.value = ''
  if (appliedQuery.value) {
    appliedQuery.value = ''
    void refresh(true)
  }
}

async function selectCapture(capture: CaptureRecord) {
  selectedId.value = capture.id
  const requestId = ++detailSeq
  detailLoading.value = true
  detailError.value = ''
  detail.value = null
  try {
    const response = await get<{ ok: boolean; capture?: CaptureRecord; error?: string }>(
      `/api/transport/listeners/${encodeURIComponent(props.listenerId)}/captures/${encodeURIComponent(capture.id)}`,
    )
    if (requestId !== detailSeq) return
    if (!response.ok || !response.capture) {
      detailError.value = response.error || t('listeners.captures.detailError')
      return
    }
    detail.value = response.capture
  } catch (err) {
    if (requestId === detailSeq) detailError.value = errorMessage(err)
  } finally {
    if (requestId === detailSeq) detailLoading.value = false
  }
}

async function clearCaptures() {
  if (!window.confirm(t('listeners.captures.confirmClear'))) return
  clearing.value = true
  let cleared = false
  try {
    const response = await del<{ ok: boolean; error?: string }>(
      `/api/transport/listeners/${encodeURIComponent(props.listenerId)}/captures`,
    )
    if (!response.ok) {
      ui.notify('error', t('listeners.captures.clearFailed'), response.error)
    } else {
      cleared = true
      ui.notify('success', t('listeners.captures.cleared'))
    }
  } catch (err) {
    ui.toastError(err, t('listeners.captures.clearFailed'))
  } finally {
    clearing.value = false
  }
  if (cleared) {
    captures.value = []
    total.value = 0
    totalBytes.value = 0
    categories.value = { https: 0, 'mysql-tls': 0, 'plain-http': 0, 'plain-mysql': 0 }
    selectedId.value = ''
    detail.value = null
    detailError.value = ''
    detailLoading.value = false
    detailSeq += 1
  }
  await refresh(true)
}

async function copyCapture() {
  if (!detail.value) return
  copying.value = true
  try {
    const ok = await copyText(JSON.stringify(detail.value, null, 2))
    if (ok) ui.notify('success', t('listeners.captures.copied'))
    else ui.notify('error', t('listeners.captures.copyFailed'))
  } catch {
    ui.notify('error', t('listeners.captures.copyFailed'))
  } finally {
    copying.value = false
  }
}

async function copySql(value: string) {
  if (!value) return
  try {
    const ok = await copyText(value)
    if (ok) ui.notify('success', t('listeners.captures.sqlCopied'))
    else ui.notify('error', t('listeners.captures.sqlCopyFailed'))
  } catch {
    ui.notify('error', t('listeners.captures.sqlCopyFailed'))
  }
}

async function copyCaptureItem(capture: CaptureRecord) {
  if (copyingId.value) return
  copyingId.value = capture.id
  try {
    let record: CaptureRecord | null =
      detail.value?.id === capture.id ? detail.value : null
    if (!record) {
      const response = await get<{ ok: boolean; capture?: CaptureRecord; error?: string }>(
        `/api/transport/listeners/${encodeURIComponent(props.listenerId)}` +
          `/captures/${encodeURIComponent(capture.id)}`,
      )
      if (!response.ok || !response.capture) {
        ui.notify('error', t('listeners.captures.copyFailed'), response.error)
        return
      }
      record = response.capture
    }
    const ok = await copyText(JSON.stringify(record, null, 2))
    if (ok) ui.notify('success', t('listeners.captures.copied'))
    else ui.notify('error', t('listeners.captures.copyFailed'))
  } catch (err) {
    ui.toastError(err, t('listeners.captures.copyFailed'))
  } finally {
    copyingId.value = ''
  }
}

function fileNameFromDisposition(header: string): string {
  if (!header) return ''
  const star = /filename\*\s*=\s*UTF-8''([^;]+)/i.exec(header)
  if (star?.[1]) {
    try {
      return decodeURIComponent(star[1].trim().replace(/^"|"$/g, ''))
    } catch {
      return star[1].trim().replace(/^"|"$/g, '')
    }
  }
  const plain = /filename\s*=\s*"?([^";]+)"?/i.exec(header)
  return plain?.[1]?.trim() ?? ''
}

async function exportCapture(format: 'json' | 'text') {
  const capture = detail.value
  if (!capture) return
  exporting.value = format
  const url =
    `/api/transport/listeners/${encodeURIComponent(props.listenerId)}` +
    `/captures/${encodeURIComponent(capture.id)}/export?format=${format}`
  try {
    const response = await fetch(url, { credentials: 'same-origin' })
    if (!response.ok) {
      let message = `request failed with HTTP ${response.status}`
      try {
        const payload = await response.json() as { error?: string }
        if (payload && typeof payload.error === 'string') message = payload.error
      } catch {
        // Keep the HTTP status fallback.
      }
      throw new Error(message)
    }
    const blob = await response.blob()
    const filename =
      fileNameFromDisposition(response.headers.get('content-disposition') || '') ||
      `uvscope-capture-${capture.category}-${capture.id}.${format === 'text' ? 'txt' : 'json'}`
    downloadBlob(filename, blob)
    ui.notify('success', t('listeners.captures.exported'), filename)
  } catch (err) {
    ui.toastError(err, t('listeners.captures.exportFailed'))
  } finally {
    exporting.value = ''
  }
}

function resetState() {
  if (searchTimer) {
    window.clearTimeout(searchTimer)
    searchTimer = undefined
  }
  requestSeq += 1
  detailSeq += 1
  category.value = 'all'
  searchInput.value = ''
  appliedQuery.value = ''
  captures.value = []
  total.value = 0
  totalBytes.value = 0
  limitBytes.value = props.cacheLimitBytes || CACHE_LIMIT_DEFAULT_BYTES
  categories.value = { https: 0, 'mysql-tls': 0, 'plain-http': 0, 'plain-mysql': 0 }
  listError.value = ''
  loading.value = false
  refreshing.value = false
  selectedId.value = ''
  detail.value = null
  detailLoading.value = false
  detailError.value = ''
  copyingId.value = ''
}

function startPolling() {
  if (timer) return
  timer = window.setInterval(() => {
    if (pollBusy || loading.value) return
    pollBusy = true
    void refresh(false).finally(() => {
      pollBusy = false
    })
  }, 1500)
}

function stopPolling() {
  if (timer) window.clearInterval(timer)
  timer = undefined
  if (searchTimer) window.clearTimeout(searchTimer)
  searchTimer = undefined
}

watch(
  () => props.listenerId,
  () => {
    resetState()
    void refresh(true)
  },
)

onMounted(() => {
  void refresh(true)
  startPolling()
})
onActivated(() => {
  void refresh(false)
  startPolling()
})
onDeactivated(stopPolling)
onBeforeUnmount(stopPolling)
</script>

<template>
  <section class="card listener-captures">
    <header class="card__head">
      <div>
        <span class="eyebrow">{{ t('listeners.captures.eyebrow') }}</span>
        <h3>{{ t('listeners.captures.title') }}</h3>
      </div>
      <div class="card__tools listener-captures__tools">
        <span v-if="refreshing && !loading" class="spinner spinner--sm" />
        <span class="chip mono">
          {{ t('listeners.captures.usage', { total, used: formatBytes(totalBytes), limit: formatBytes(limitBytes) }) }}
        </span>
        <button
          class="button button--sm"
          :disabled="clearing || (!total && !captures.length)"
          @click="clearCaptures"
        >
          <span v-if="clearing" class="spinner spinner--sm" />
          <Icon v-else name="trash" :size="13" />
          {{ t('listeners.captures.clear') }}
        </button>
      </div>
    </header>

    <div class="capture-toolbar">
      <div class="capture-tabs" role="tablist">
        <button
          v-for="tab in tabs"
          :key="tab.value"
          type="button"
          role="tab"
          :aria-selected="category === tab.value"
          :class="{ active: category === tab.value }"
          @click="setCategory(tab.value)"
        >
          {{ tab.label }}
          <span class="count">{{ tab.count }}</span>
        </button>
      </div>
      <div class="search-box capture-search">
        <Icon name="search" :size="14" />
        <input
          v-model="searchInput"
          class="mono"
          :placeholder="t('listeners.captures.searchPlaceholder')"
          spellcheck="false"
          :aria-label="t('listeners.captures.searchPlaceholder')"
          @input="onSearchInput"
          @keydown.enter.prevent="applySearch"
        />
        <button
          v-if="searchInput"
          type="button"
          class="icon-button icon-button--sm"
          :title="t('listeners.captures.clearSearch')"
          @click="clearSearch"
        >
          <Icon name="close" :size="13" />
        </button>
      </div>
    </div>

    <div v-if="listError" class="inline-alert inline-alert--danger capture-list-error">
      <Icon name="alert" :size="16" />
      <span>{{ listError }}</span>
    </div>

    <div class="capture-layout">
      <div class="capture-list-pane">
        <div v-if="loading" class="session-empty">
          <span class="spinner spinner--sm" />
          <span>{{ t('listeners.captures.loading') }}</span>
        </div>
        <div v-else-if="captures.length" class="capture-list">
          <div
            v-for="capture in captures"
            :key="capture.id"
            class="capture-item"
            :class="{ 'capture-item--active': capture.id === selectedId }"
            role="button"
            tabindex="0"
            @click="selectCapture(capture)"
            @keydown.enter.prevent="selectCapture(capture)"
            @keydown.space.prevent="selectCapture(capture)"
          >
            <span class="capture-category" :class="`capture-category--${capture.category}`">
              {{ categoryLabel(capture.category) }}
            </span>
            <span class="capture-item__body">
              <strong class="mono">{{ capture.summary || capture.id }}</strong>
              <small class="mono">
                {{ formatTime(capture.at) }} · {{ formatBytes(capture.bytes) }} · {{ shortSession(capture.sessionId) }}
              </small>
            </span>
            <button
              type="button"
              class="icon-button icon-button--sm capture-item__copy"
              :title="t('listeners.captures.copyItem')"
              :aria-label="t('listeners.captures.copyItem')"
              :disabled="copyingId !== ''"
              @click.stop="copyCaptureItem(capture)"
              @keydown.enter.stop
              @keydown.space.stop
            >
              <span v-if="copyingId === capture.id" class="spinner spinner--sm" />
              <Icon v-else name="copy" :size="12" />
            </button>
          </div>
        </div>
        <div v-else class="session-empty capture-list-empty">
          <Icon name="filter" :size="18" />
          <span>{{ emptyHint }}</span>
        </div>
      </div>

      <div class="capture-detail-pane">
        <div v-if="detailLoading" class="session-empty">
          <span class="spinner spinner--sm" />
          <span>{{ t('listeners.captures.detailLoading') }}</span>
        </div>
        <div v-else-if="detailError" class="inline-alert inline-alert--danger">
          <Icon name="alert" :size="16" />
          <span>{{ detailError }}</span>
        </div>
        <ListenerCaptureDetail
          v-else-if="detail"
          :capture="detail"
          :category-label="categoryLabel(detail.category)"
          :copying="copying"
          :exporting="exporting"
          @copy="copyCapture"
          @copy-sql="copySql"
          @export="exportCapture"
        />
        <div v-else class="session-empty capture-detail-empty">
          <Icon name="eye" :size="20" />
          <span>{{ t('listeners.captures.select') }}</span>
        </div>
      </div>
    </div>
  </section>
</template>
