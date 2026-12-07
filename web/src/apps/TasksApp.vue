<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import Icon from '../components/Icon.vue'
import { errorMessage, get, post } from '../api'
import { useAuthStore } from '../stores/auth'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'

defineOptions({ name: 'TasksApp' })

interface ProcessInfo {
  pid: number
  ppid: number
  name: string
  user: string
  state: string
  cpu: number
  memory: number
  threads: number
  command: string
  startedAt: string
}

interface SystemInfo {
  platform: string
  hostname: string
  cpuCount: number
  load: number[]
  memoryTotal: number
  memoryUsed: number
  memoryAvailable: number
  uptimeSeconds: number
  processCount: number
  sampledAt: string
}

const auth = useAuthStore()
const i18n = useI18nStore()
const ui = useUiStore()
const t = i18n.t

const processes = ref<ProcessInfo[]>([])
const system = ref<SystemInfo | null>(null)
const loading = ref(true)
const refreshing = ref(false)
const errorText = ref('')
const query = ref('')
const sortKey = ref<'cpu' | 'memory' | 'pid' | 'name'>('cpu')
const sortDir = ref<'asc' | 'desc'>('desc')
const autoRefresh = ref(true)
const lastUpdated = ref<Date | null>(null)
const killing = ref<number[]>([])

const canKill = computed(() => auth.canKillProcesses)
let timer: number | undefined

const sorted = computed(() => {
  const text = query.value.trim().toLowerCase()
  const filtered = processes.value.filter((item) => {
    if (!text) return true
    return (
      item.name.toLowerCase().includes(text) ||
      item.user.toLowerCase().includes(text) ||
      item.command.toLowerCase().includes(text) ||
      String(item.pid).includes(text)
    )
  })
  const direction = sortDir.value === 'asc' ? 1 : -1
  return filtered.sort((left, right) => {
    let result = 0
    if (sortKey.value === 'cpu') result = left.cpu - right.cpu
    else if (sortKey.value === 'memory') result = left.memory - right.memory
    else if (sortKey.value === 'pid') result = left.pid - right.pid
    else result = left.name.localeCompare(right.name)
    if (result === 0) result = left.pid - right.pid
    return result * direction
  })
})

const memoryPercent = computed(() => {
  if (!system.value || !system.value.memoryTotal) return 0
  return Math.min(100, (system.value.memoryUsed / system.value.memoryTotal) * 100)
})

function formatBytes(bytes: number) {
  if (!bytes) return '0 B'
  const units = ['B', 'KB', 'MB', 'GB', 'TB']
  let value = bytes
  let unit = 0
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024
    unit += 1
  }
  return `${value >= 10 || unit === 0 ? Math.round(value) : value.toFixed(1)} ${units[unit]}`
}

function formatUptime(seconds: number) {
  const days = Math.floor(seconds / 86400)
  const hours = Math.floor((seconds % 86400) / 3600)
  const minutes = Math.floor((seconds % 3600) / 60)
  if (days > 0) return `${days}d ${hours}h`
  if (hours > 0) return `${hours}h ${minutes}m`
  return `${minutes}m`
}

function formatCpu(cpu: number) {
  return `${cpu.toFixed(1)}%`
}

function cpuWidth(cpu: number) {
  return `${Math.max(1.5, Math.min(100, cpu))}%`
}

function formatTime(date: Date | null) {
  if (!date) return '—'
  return date.toLocaleTimeString(i18n.locale, { hour: '2-digit', minute: '2-digit', second: '2-digit' })
}

function stateLabel(state: string) {
  return t(`tasks.state.${state}`)
}

function toggleSort(key: 'cpu' | 'memory' | 'pid' | 'name') {
  if (sortKey.value === key) {
    sortDir.value = sortDir.value === 'asc' ? 'desc' : 'asc'
    return
  }
  sortKey.value = key
  sortDir.value = key === 'pid' || key === 'name' ? 'asc' : 'desc'
}

async function load() {
  if (refreshing.value) return
  refreshing.value = true
  try {
    const response = await get<{ ok: boolean; system: SystemInfo; processes: ProcessInfo[] }>(
      '/api/processes',
    )
    system.value = response.system
    processes.value = response.processes || []
    lastUpdated.value = new Date()
    errorText.value = ''
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    refreshing.value = false
    loading.value = false
  }
}

async function kill(item: ProcessInfo) {
  if (!canKill.value || killing.value.includes(item.pid)) return
  if (!window.confirm(t('tasks.killConfirm', { name: item.name, pid: item.pid }))) return
  killing.value = [...killing.value, item.pid]
  try {
    await post(`/api/processes/${item.pid}/kill`, {})
    ui.notify('success', t('tasks.killed'), `${item.name} · ${item.pid}`)
    window.setTimeout(() => void load(), 400)
  } catch (error) {
    ui.toastError(error, t('tasks.killFailed'))
  } finally {
    killing.value = killing.value.filter((pid) => pid !== item.pid)
  }
}

function onVisibility() {
  if (document.visibilityState === 'visible' && autoRefresh.value) void load()
}

onMounted(() => {
  void load()
  timer = window.setInterval(() => {
    if (autoRefresh.value && document.visibilityState !== 'hidden') void load()
  }, 3000)
  document.addEventListener('visibilitychange', onVisibility)
})

onBeforeUnmount(() => {
  window.clearInterval(timer)
  document.removeEventListener('visibilitychange', onVisibility)
})
</script>

<template>
  <div class="tasks-app">
    <div class="tasks__summary">
      <div class="tasks__stat">
        <span>{{ t('tasks.system.cores') }}</span>
        <strong>{{ system?.cpuCount ?? '—' }}</strong>
        <small>
          {{ t('tasks.system.load') }}
          {{ system?.platform === 'linux' ? (system?.load || []).map((v) => v.toFixed(2)).join(' / ') : '—' }}
        </small>
      </div>
      <div class="tasks__stat">
        <span>{{ t('tasks.system.memory') }}</span>
        <strong>{{ formatBytes(system?.memoryUsed ?? 0) }}</strong>
        <small>{{ formatBytes(system?.memoryTotal ?? 0) }}</small>
        <i class="tasks__meter"><b :style="{ width: `${memoryPercent}%` }" /></i>
      </div>
      <div class="tasks__stat">
        <span>{{ t('tasks.system.uptime') }}</span>
        <strong>{{ formatUptime(system?.uptimeSeconds ?? 0) }}</strong>
        <small>{{ system?.hostname || '—' }}</small>
      </div>
      <div class="tasks__stat">
        <span>{{ t('tasks.system.processes') }}</span>
        <strong>{{ system?.processCount ?? processes.length }}</strong>
        <small>{{ t('tasks.system.updated') }} {{ formatTime(lastUpdated) }}</small>
      </div>
    </div>

    <div class="tasks__bar">
      <label class="tasks__search">
        <Icon name="search" :size="14" />
        <input v-model="query" type="search" :placeholder="t('tasks.search')" :aria-label="t('tasks.search')" />
      </label>
      <button class="tasks__button" type="button" :disabled="refreshing" @click="load">
        <Icon name="refresh" :size="15" :class="{ 'tasks__spin': refreshing }" />
        <span>{{ t('tasks.refresh') }}</span>
      </button>
      <label class="tasks__auto">
        <input v-model="autoRefresh" type="checkbox" />
        <span>{{ t('tasks.auto') }}</span>
      </label>
      <span class="tasks__spacer" />
      <span class="tasks__count">{{ t('tasks.count', { count: sorted.length }) }}</span>
    </div>

    <div v-if="errorText" class="tasks__error">{{ errorText }}</div>

    <div v-if="loading" class="tasks__empty">
      <span class="tasks__spinner" />
      <p>{{ t('tasks.loading') }}</p>
    </div>

    <div v-else class="tasks__list">
      <div class="tasks__head">
        <button type="button" @click="toggleSort('pid')">PID <i v-if="sortKey === 'pid'">{{ sortDir === 'asc' ? '↑' : '↓' }}</i></button>
        <button type="button" @click="toggleSort('name')">{{ t('tasks.table.name') }} <i v-if="sortKey === 'name'">{{ sortDir === 'asc' ? '↑' : '↓' }}</i></button>
        <span>{{ t('tasks.table.user') }}</span>
        <button type="button" @click="toggleSort('cpu')">{{ t('tasks.table.cpu') }} <i v-if="sortKey === 'cpu'">{{ sortDir === 'asc' ? '↑' : '↓' }}</i></button>
        <button type="button" @click="toggleSort('memory')">{{ t('tasks.table.memory') }} <i v-if="sortKey === 'memory'">{{ sortDir === 'asc' ? '↑' : '↓' }}</i></button>
        <span>{{ t('tasks.table.threads') }}</span>
        <span>{{ t('tasks.table.state') }}</span>
        <span>{{ t('tasks.table.actions') }}</span>
      </div>

      <div v-for="item in sorted" :key="item.pid" class="tasks__row">
        <span class="tasks__pid">{{ item.pid }}</span>
        <span class="tasks__name" :title="item.command || item.name">
          <strong>{{ item.name }}</strong>
          <small>{{ item.command || '—' }}</small>
        </span>
        <span class="tasks__user" :title="item.user">{{ item.user || '—' }}</span>
        <span class="tasks__cpu">
          <i class="tasks__cpu-bar"><b :style="{ width: cpuWidth(item.cpu) }" /></i>
          <em>{{ formatCpu(item.cpu) }}</em>
        </span>
        <span class="tasks__memory">{{ formatBytes(item.memory) }}</span>
        <span class="tasks__threads">{{ item.threads }}</span>
        <span class="tasks__state" :data-state="item.state">{{ stateLabel(item.state) }}</span>
        <span class="tasks__actions">
          <button
            v-if="canKill"
            class="tasks__kill"
            type="button"
            :title="t('tasks.kill')"
            :disabled="killing.includes(item.pid)"
            @click="kill(item)"
          >
            <Icon name="close" :size="14" />
          </button>
          <span v-else class="tasks__locked"><Icon name="lock" :size="13" /></span>
        </span>
      </div>

      <div v-if="!sorted.length" class="tasks__empty tasks__empty--inline">
        <Icon name="activity" :size="28" />
        <p>{{ t('tasks.empty') }}</p>
      </div>
    </div>
  </div>
</template>

<style scoped>
.tasks-app {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  background: var(--panel-soft);
  color: var(--text);
}

.tasks__summary {
  display: grid;
  grid-template-columns: repeat(4, minmax(0, 1fr));
  gap: 8px;
  padding: 10px 12px 4px;
  flex: 0 0 auto;
}

.tasks__stat {
  display: flex;
  flex-direction: column;
  gap: 3px;
  min-width: 0;
  padding: 9px 11px;
  border: 1px solid var(--border);
  border-radius: 10px;
  background: var(--panel);
}

.tasks__stat > span {
  color: var(--faint);
  font-size: 9px;
  font-weight: 700;
  letter-spacing: 0.09em;
  text-transform: uppercase;
}

.tasks__stat strong {
  color: var(--text-strong);
  font-size: 17px;
  font-weight: 660;
  letter-spacing: -0.02em;
  font-variant-numeric: tabular-nums;
}

.tasks__stat small {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--muted);
  font-size: 10px;
}

.tasks__meter {
  display: block;
  height: 3px;
  margin-top: 3px;
  overflow: hidden;
  border-radius: 99px;
  background: var(--border);
}

.tasks__meter b {
  display: block;
  height: 100%;
  border-radius: inherit;
  background: linear-gradient(90deg, var(--accent), var(--ok));
}

.tasks__bar {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 7px 12px;
  flex: 0 0 auto;
  flex-wrap: wrap;
}

.tasks__search {
  display: flex;
  align-items: center;
  gap: 6px;
  height: 30px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel);
  color: var(--faint);
  min-width: 180px;
  flex: 1;
  max-width: 360px;
}

.tasks__search input {
  flex: 1;
  min-width: 0;
  border: 0;
  outline: 0;
  background: transparent;
  color: var(--text);
  font-size: 12px;
}

.tasks__button {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  height: 30px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel);
  color: var(--text);
  font-size: 11.5px;
  cursor: pointer;
}

.tasks__button:hover:not(:disabled) {
  border-color: var(--border-strong);
  background: var(--panel-hover);
}

.tasks__button:disabled {
  opacity: 0.55;
  cursor: wait;
}

.tasks__spin {
  animation: tasks-spin 0.8s linear infinite;
}

.tasks__auto {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  color: var(--muted);
  font-size: 11px;
  cursor: pointer;
  white-space: nowrap;
}

.tasks__auto input {
  accent-color: var(--accent);
}

.tasks__spacer {
  flex: 1;
}

.tasks__count {
  color: var(--faint);
  font-size: 10.5px;
  font-variant-numeric: tabular-nums;
  white-space: nowrap;
}

.tasks__error {
  margin: 0 12px 6px;
  padding: 7px 10px;
  border: 1px solid rgba(var(--danger-rgb), 0.3);
  border-radius: 8px;
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
  font-size: 11.5px;
}

.tasks__list {
  flex: 1;
  min-height: 0;
  overflow: auto;
}

.tasks__head,
.tasks__row {
  display: grid;
  grid-template-columns: 74px minmax(0, 1.7fr) 110px 130px 88px 58px 82px 52px;
  align-items: center;
  gap: 8px;
  padding: 0 12px;
}

.tasks__head {
  position: sticky;
  top: 0;
  z-index: 2;
  height: 30px;
  border-top: 1px solid var(--border);
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  color: var(--faint);
  font-size: 9px;
  font-weight: 700;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}

.tasks__head button {
  display: inline-flex;
  align-items: center;
  gap: 3px;
  padding: 0;
  border: 0;
  background: transparent;
  color: inherit;
  font: inherit;
  letter-spacing: inherit;
  text-transform: inherit;
  cursor: pointer;
  text-align: left;
}

.tasks__head button:hover {
  color: var(--text);
}

.tasks__head i {
  font-style: normal;
  color: var(--accent);
}

.tasks__row {
  min-height: 40px;
  border-bottom: 1px solid rgba(148, 163, 184, 0.07);
}

.tasks__row:hover {
  background: var(--panel-hover);
}

.tasks__pid {
  color: var(--faint);
  font-family: var(--font-mono);
  font-size: 11px;
  font-variant-numeric: tabular-nums;
}

.tasks__name {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.tasks__name strong {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--text);
  font-size: 12px;
  font-weight: 600;
}

.tasks__name small {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--faint);
  font-family: var(--font-mono);
  font-size: 9.5px;
}

.tasks__user,
.tasks__memory,
.tasks__threads {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--muted);
  font-size: 11px;
  font-variant-numeric: tabular-nums;
}

.tasks__cpu {
  display: flex;
  align-items: center;
  gap: 7px;
}

.tasks__cpu-bar {
  flex: 1;
  height: 4px;
  overflow: hidden;
  border-radius: 99px;
  background: var(--border);
}

.tasks__cpu-bar b {
  display: block;
  height: 100%;
  border-radius: inherit;
  background: linear-gradient(90deg, var(--accent), var(--warn));
}

.tasks__cpu em {
  min-width: 42px;
  color: var(--text);
  font-size: 10.5px;
  font-style: normal;
  font-variant-numeric: tabular-nums;
  text-align: right;
}

.tasks__state {
  justify-self: start;
  padding: 2px 7px;
  border: 1px solid var(--border);
  border-radius: 999px;
  color: var(--muted);
  font-size: 9.5px;
  white-space: nowrap;
}

.tasks__state[data-state='running'] {
  border-color: rgba(var(--ok-rgb), 0.3);
  background: rgba(var(--ok-rgb), 0.1);
  color: var(--ok);
}

.tasks__state[data-state='zombie'],
.tasks__state[data-state='dead'] {
  border-color: rgba(var(--danger-rgb), 0.3);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
}

.tasks__actions {
  display: flex;
  justify-content: flex-end;
}

.tasks__kill {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  border: 1px solid rgba(var(--danger-rgb), 0.25);
  border-radius: 7px;
  background: transparent;
  color: var(--danger);
  cursor: pointer;
}

.tasks__kill:hover:not(:disabled) {
  background: rgba(var(--danger-rgb), 0.14);
  border-color: rgba(var(--danger-rgb), 0.45);
}

.tasks__kill:disabled {
  opacity: 0.4;
  cursor: wait;
}

.tasks__locked {
  display: grid;
  place-items: center;
  width: 26px;
  height: 26px;
  color: var(--faint);
}

.tasks__empty {
  flex: 1;
  min-height: 200px;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 9px;
  padding: 24px;
  color: var(--muted);
  text-align: center;
  font-size: 12px;
}

.tasks__empty--inline {
  min-height: 160px;
}

.tasks__spinner {
  width: 20px;
  height: 20px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: tasks-spin 0.8s linear infinite;
}

@keyframes tasks-spin {
  to {
    transform: rotate(360deg);
  }
}

@media (max-width: 900px) {
  .tasks__summary {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }
}

@media (max-width: 767px) {
  .tasks__summary {
    padding: 8px 8px 2px;
    gap: 6px;
  }

  .tasks__stat {
    padding: 8px 9px;
  }

  .tasks__stat strong {
    font-size: 15px;
  }

  .tasks__bar {
    padding: 6px 8px;
  }

  .tasks__search {
    min-width: 120px;
    flex-basis: 100%;
  }

  .tasks__button span {
    display: none;
  }

  .tasks__head,
  .tasks__row {
    grid-template-columns: 54px minmax(0, 1fr) 82px 72px 36px;
    gap: 6px;
    padding: 0 8px;
  }

  .tasks__head span:nth-child(3),
  .tasks__head span:nth-child(6),
  .tasks__head span:nth-child(7),
  .tasks__row .tasks__user,
  .tasks__row .tasks__threads,
  .tasks__row .tasks__state {
    display: none;
  }

  .tasks__name small {
    display: none;
  }
}
</style>
