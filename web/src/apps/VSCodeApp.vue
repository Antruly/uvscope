<script setup lang="ts">
import { computed, onMounted, ref } from 'vue'
import Icon from '../components/Icon.vue'
import { useDesktopStore } from '../stores/desktop'
import { useI18nStore } from '../stores/i18n'

defineOptions({ name: 'VSCodeApp' })

const desktop = useDesktopStore()
const i18n = useI18nStore()
const t = i18n.t

const frame = ref<HTMLIFrameElement | null>(null)
const loaded = ref(false)
const reloadKey = ref(0)
const showHint = ref(true)

function hostBase() {
  const host = window.location.host
  if (host.startsWith('[')) {
    const close = host.indexOf(']')
    return close >= 0 ? host.slice(0, close + 1) : host
  }
  const colon = host.lastIndexOf(':')
  return colon >= 0 ? host.slice(0, colon) : host
}

const url = computed(() => `https://${hostBase()}:8446/`)

function reload() {
  loaded.value = false
  reloadKey.value += 1
}

function openExternal() {
  window.open(url.value, '_blank', 'noopener,noreferrer')
}

function onLoad() {
  loaded.value = true
}

onMounted(() => {
  window.setTimeout(() => {
    showHint.value = false
  }, 15000)
})
</script>

<template>
  <div class="vscode-app">
    <div class="vscode__bar">
      <span class="vscode__brand">
        <Icon name="code" :size="16" />
        <strong>VS Code</strong>
      </span>
      <button class="vscode__button" type="button" :title="t('vscode.reload')" @click="reload">
        <Icon name="refresh" :size="15" />
        <span>{{ t('vscode.reload') }}</span>
      </button>
      <button class="vscode__button" type="button" :title="t('vscode.openExternal')" @click="openExternal">
        <Icon name="external" :size="15" />
        <span>{{ t('vscode.openExternal') }}</span>
      </button>
      <span class="vscode__spacer" />
      <span class="vscode__url">{{ url }}</span>
    </div>

    <div v-if="desktop.isMobile" class="vscode__mobile">
      <Icon name="monitor" :size="28" />
      <p>{{ t('vscode.mobileHint') }}</p>
      <button class="button button--primary button--sm" type="button" @click="openExternal">
        {{ t('vscode.openExternal') }}
      </button>
    </div>

    <div class="vscode__stage">
      <iframe
        ref="frame"
        :key="reloadKey"
        :src="url"
        class="vscode__frame"
        :title="t('vscode.title')"
        allow="clipboard-read; clipboard-write; fullscreen"
        referrerpolicy="no-referrer"
        @load="onLoad"
      />
      <div v-if="!loaded && !desktop.isMobile" class="vscode__loading">
        <span class="vscode__spinner" />
        <p>{{ t('vscode.loading') }}</p>
        <small>{{ t('vscode.loadingHint') }}</small>
      </div>
    </div>

    <div v-if="showHint" class="vscode__hint">
      <Icon name="lock" :size="14" />
      <span>{{ t('vscode.passwordHint') }}</span>
    </div>
  </div>
</template>

<style scoped>
.vscode-app {
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  background: #05080d;
  color: var(--text);
}

.vscode__bar {
  display: flex;
  align-items: center;
  gap: 6px;
  padding: 7px 10px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  flex: 0 0 auto;
}

.vscode__brand {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  color: var(--accent);
  font-size: 12px;
  white-space: nowrap;
}

.vscode__button {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  height: 30px;
  padding: 0 9px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 11.5px;
  cursor: pointer;
}

.vscode__button:hover {
  border-color: var(--border-strong);
  background: var(--panel-hover);
}

.vscode__spacer {
  flex: 1;
}

.vscode__url {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--faint);
  font-family: var(--font-mono);
  font-size: 10px;
}

.vscode__stage {
  position: relative;
  flex: 1;
  min-height: 0;
  background: #0b0f16;
}

.vscode__frame {
  width: 100%;
  height: 100%;
  border: 0;
  background: #fff;
}

.vscode__loading {
  position: absolute;
  inset: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 9px;
  background: rgba(5, 8, 13, 0.86);
  color: var(--muted);
  text-align: center;
  font-size: 12px;
}

.vscode__loading p {
  margin: 0;
}

.vscode__loading small {
  max-width: 420px;
  color: var(--faint);
  font-size: 10.5px;
  line-height: 1.6;
}

.vscode__spinner {
  width: 22px;
  height: 22px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: vscode-spin 0.8s linear infinite;
}

.vscode__mobile {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 9px 12px;
  border-bottom: 1px solid rgba(var(--warn-rgb), 0.25);
  background: rgba(var(--warn-rgb), 0.08);
  color: var(--warn);
  font-size: 11px;
}

.vscode__mobile p {
  flex: 1;
  margin: 0;
  line-height: 1.5;
}

.vscode__hint {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 6px 12px;
  border-top: 1px solid var(--border);
  background: var(--panel);
  color: var(--faint);
  font-size: 10px;
  flex: 0 0 auto;
}

@keyframes vscode-spin {
  to {
    transform: rotate(360deg);
  }
}

@media (max-width: 767px) {
  .vscode__url,
  .vscode__button span {
    display: none;
  }

  .vscode__button {
    width: 30px;
    padding: 0;
    justify-content: center;
  }

  .vscode__mobile {
    flex-wrap: wrap;
  }
}
</style>
