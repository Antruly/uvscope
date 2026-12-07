<script setup lang="ts">
import { computed, onMounted, ref } from 'vue'
import Icon from '../components/Icon.vue'
import TerminalPane from './TerminalPane.vue'
import { del, errorMessage, get, post } from '../api'
import { useAuthStore } from '../stores/auth'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'
import type { TerminalSession } from './terminal-types'

const auth = useAuthStore()
const ui = useUiStore()
const i18n = useI18nStore()
const t = i18n.t

const sessions = ref<TerminalSession[]>([])
const activeId = ref('')
const loading = ref(true)
const busy = ref(false)
const errorText = ref('')
const status = ref('connecting')
const pane = ref<InstanceType<typeof TerminalPane> | null>(null)

const canOperate = computed(() => auth.canUseTerminal)
const activeSession = computed(
  () => sessions.value.find((item) => item.id === activeId.value) || null,
)
const statusLabel = computed(() => t(`desktop.terminal.status.${status.value}`))

const mobileKeys = [
  { label: 'Esc', data: '\x1b' },
  { label: 'Tab', data: '\t' },
  { label: 'Ctrl+C', data: '\x03' },
  { label: 'Ctrl+D', data: '\x04' },
  { label: 'Ctrl+Z', data: '\x1a' },
  { label: '←', data: '\x1b[D' },
  { label: '↑', data: '\x1b[A' },
  { label: '↓', data: '\x1b[B' },
  { label: '→', data: '\x1b[C' },
  { label: 'Enter', data: '\r' },
]

function stateLabel(state: string) {
  return t(`terminal.state.${state}`)
}

function sortSessions(list: TerminalSession[]) {
  return [...list].sort((a, b) => {
    const rank = (state: string) => (state === 'running' ? 0 : state === 'starting' ? 1 : 2)
    return rank(a.state) - rank(b.state) || b.createdAt.localeCompare(a.createdAt)
  })
}

async function loadSessions() {
  const response = await get<{ ok: boolean; sessions: TerminalSession[] }>(
    '/api/terminal/sessions',
  )
  const own = (response.sessions || []).filter((item) => item.ownerId === auth.user?.id)
  sessions.value = sortSessions(own)
  if (!sessions.value.some((item) => item.id === activeId.value)) {
    activeId.value = sessions.value[0]?.id || ''
  }
  return sessions.value
}

async function createSession() {
  busy.value = true
  errorText.value = ''
  try {
    const response = await post<{ ok: boolean; session?: TerminalSession; error?: string }>(
      '/api/terminal/sessions',
      {
        name: t('desktop.terminal.defaultName'),
        shell: '',
        cwd: '',
        cols: 100,
        rows: 30,
        isolated: false,
      },
    )
    if (!response.ok || !response.session) {
      errorText.value = response.error || t('desktop.terminal.createFailed')
      return
    }
    sessions.value = sortSessions([response.session, ...sessions.value])
    activeId.value = response.session.id
    status.value = 'connecting'
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    busy.value = false
  }
}

async function closeActive() {
  const session = activeSession.value
  if (!session || busy.value) return
  if (!window.confirm(t('desktop.terminal.closeConfirm', { name: session.name }))) return
  busy.value = true
  try {
    const response = await del<{ ok: boolean; error?: string }>(
      `/api/terminal/sessions/${session.id}`,
    )
    if (!response.ok) {
      errorText.value = response.error || t('desktop.terminal.closeFailed')
      return
    }
    sessions.value = sessions.value.filter((item) => item.id !== session.id)
    activeId.value = sessions.value[0]?.id || ''
    if (!activeId.value) await createSession()
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    busy.value = false
  }
}

function selectSession() {
  status.value = 'connecting'
  errorText.value = ''
}

function sendKey(data: string) {
  pane.value?.send(data)
  pane.value?.focus()
}

async function pasteClipboard() {
  try {
    const text = await navigator.clipboard.readText()
    if (text) {
      pane.value?.send(text)
      pane.value?.focus()
    }
  } catch {
    ui.notify('warning', t('desktop.terminal.pasteFailed'))
  }
}

function onStatus(state: string) {
  status.value = state
}

function onExit(code: number) {
  status.value = 'exited'
  const session = activeSession.value
  if (session) session.state = 'exited'
  ui.notify('info', t('terminal.exitedWith', { code }))
}

function onDenied() {
  errorText.value = t('desktop.terminal.denied')
}

function onError(message: string) {
  errorText.value = message
}

onMounted(async () => {
  if (!canOperate.value) {
    loading.value = false
    return
  }
  try {
    await loadSessions()
    if (!sessions.value.length) await createSession()
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    loading.value = false
  }
})
</script>

<template>
  <div class="term-app">
    <div class="term-app__bar">
      <template v-if="canOperate">
        <Icon name="terminal" :size="16" />
        <select
          v-model="activeId"
          class="term-app__select"
          :aria-label="t('desktop.terminal.sessions')"
          @change="selectSession"
        >
          <option v-for="session in sessions" :key="session.id" :value="session.id">
            {{ session.name }} · {{ stateLabel(session.state) }}
          </option>
        </select>
        <span class="term-app__status" :data-state="status">
          <span class="term-app__dot" />
          {{ statusLabel }}
        </span>
        <span class="term-app__spacer" />
        <button class="term-app__action" :disabled="busy" @click="createSession">
          <Icon name="plus" :size="15" />
          <span>{{ t('desktop.terminal.new') }}</span>
        </button>
        <button
          class="term-app__action"
          :disabled="busy || !activeSession"
          @click="closeActive"
        >
          <Icon name="trash" :size="15" />
        </button>
        <button class="term-app__action term-app__action--mobile" @click="pasteClipboard">
          <Icon name="copy" :size="15" />
          <span>{{ t('desktop.terminal.paste') }}</span>
        </button>
      </template>
      <template v-else>
        <Icon name="lock" :size="16" />
        <span>{{ t('desktop.terminal.permission') }}</span>
      </template>
    </div>

    <div v-if="!canOperate" class="term-app__empty">
      <Icon name="lock" :size="34" />
      <strong>{{ t('desktop.terminal.permissionTitle') }}</strong>
      <p>{{ t('desktop.terminal.permission') }}</p>
    </div>

    <div v-else-if="loading" class="term-app__empty">
      <span class="term-app__spinner" />
      <p>{{ t('desktop.terminal.loading') }}</p>
    </div>

    <div v-else-if="errorText && !activeSession" class="term-app__empty">
      <Icon name="alert" :size="32" />
      <strong>{{ t('desktop.terminal.unavailable') }}</strong>
      <p>{{ errorText }}</p>
      <button class="button button--sm" @click="createSession">{{ t('desktop.terminal.new') }}</button>
    </div>

    <div v-else class="term-app__pane">
      <TerminalPane
        v-if="activeSession"
        :key="activeSession.id"
        ref="pane"
        :session="activeSession"
        @status="onStatus"
        @exit="onExit"
        @denied="onDenied"
        @error="onError"
      />
      <div v-else class="term-app__empty">
        <Icon name="terminal" :size="34" />
        <strong>{{ t('desktop.terminal.noSessions') }}</strong>
        <button class="button button--sm" @click="createSession">{{ t('desktop.terminal.new') }}</button>
      </div>
    </div>

    <div v-if="canOperate && !loading && activeSession" class="term-app__keys">
      <button
        v-for="key in mobileKeys"
        :key="key.label"
        class="term-app__key"
        type="button"
        @click="sendKey(key.data)"
      >
        {{ key.label }}
      </button>
    </div>

    <div v-if="errorText && activeSession" class="term-app__error">{{ errorText }}</div>
  </div>
</template>

<style scoped>
.term-app {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  background: var(--panel-soft);
}

.term-app__bar {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 8px 12px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  color: var(--muted);
  font-size: 12px;
  flex: 0 0 auto;
}

.term-app__select {
  min-width: 0;
  max-width: 280px;
  height: 28px;
  padding: 0 8px;
  border: 1px solid var(--border);
  border-radius: 7px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 12px;
}

.term-app__status {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  white-space: nowrap;
  color: var(--muted);
}

.term-app__dot {
  width: 7px;
  height: 7px;
  border-radius: 50%;
  background: var(--faint);
}

.term-app__status[data-state='connected'] .term-app__dot {
  background: var(--ok);
  box-shadow: 0 0 8px rgba(var(--ok-rgb), 0.7);
}

.term-app__status[data-state='connecting'] .term-app__dot,
.term-app__status[data-state='reconnecting'] .term-app__dot {
  background: var(--warn);
  animation: term-pulse 1.2s ease-in-out infinite;
}

.term-app__status[data-state='denied'] .term-app__dot,
.term-app__status[data-state='disconnected'] .term-app__dot,
.term-app__status[data-state='exited'] .term-app__dot {
  background: var(--danger);
}

.term-app__spacer {
  flex: 1;
}

.term-app__action {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  height: 28px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 7px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 12px;
  cursor: pointer;
}

.term-app__action:hover:not(:disabled) {
  border-color: var(--border-strong);
  background: var(--panel-hover);
}

.term-app__action:disabled {
  opacity: 0.5;
  cursor: not-allowed;
}

.term-app__action--mobile {
  display: none;
}

.term-app__pane {
  flex: 1;
  min-height: 0;
}

.term-app__empty {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 24px;
  color: var(--muted);
  text-align: center;
}

.term-app__empty strong {
  color: var(--text);
  font-size: 14px;
}

.term-app__empty p {
  margin: 0;
  max-width: 420px;
  font-size: 12px;
  line-height: 1.6;
}

.term-app__spinner {
  width: 22px;
  height: 22px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: term-spin 0.8s linear infinite;
}

.term-app__keys {
  display: none;
  gap: 6px;
  padding: 7px 8px;
  border-top: 1px solid var(--border);
  background: var(--panel);
  overflow-x: auto;
  scrollbar-width: none;
  flex: 0 0 auto;
}

.term-app__keys::-webkit-scrollbar {
  display: none;
}

.term-app__key {
  flex: 0 0 auto;
  min-width: 40px;
  height: 34px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 7px;
  background: var(--panel-soft);
  color: var(--text);
  font-family: var(--font-mono);
  font-size: 11px;
  cursor: pointer;
}

.term-app__key:active {
  background: var(--panel-hover);
}

.term-app__error {
  padding: 7px 12px;
  border-top: 1px solid rgba(var(--danger-rgb), 0.3);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
  font-size: 12px;
  flex: 0 0 auto;
}

@keyframes term-spin {
  to {
    transform: rotate(360deg);
  }
}

@keyframes term-pulse {
  50% {
    opacity: 0.35;
  }
}

@media (max-width: 767px) {
  .term-app__bar {
    gap: 7px;
    padding: 6px 8px;
  }

  .term-app__select {
    max-width: 150px;
  }

  .term-app__action span {
    display: none;
  }

  .term-app__action--mobile {
    display: inline-flex;
  }

  .term-app__keys {
    display: flex;
  }
}
</style>
