<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import { useRouter } from 'vue-router'
import Icon from '../Icon.vue'
import { useDesktopStore } from '../../stores/desktop'
import { useI18nStore } from '../../stores/i18n'
import { useUiStore } from '../../stores/ui'
import { findDesktopApp } from '../../apps/registry'

const desktop = useDesktopStore()
const ui = useUiStore()
const i18n = useI18nStore()
const router = useRouter()
const t = i18n.t

const now = ref(new Date())
const fullscreen = ref(false)
let clockTimer: number | undefined

const time = computed(() =>
  now.value.toLocaleTimeString(i18n.locale, { hour: '2-digit', minute: '2-digit' }),
)
const date = computed(() =>
  now.value.toLocaleDateString(i18n.locale, { weekday: 'short', month: 'short', day: 'numeric' }),
)

const running = computed(() =>
  desktop.windows
    .map((win) => ({ win, app: findDesktopApp(win.appId) }))
    .filter((item) => Boolean(item.app)),
)

function toggleStart() {
  desktop.wallpaperOpen = false
  desktop.startMenuOpen = !desktop.startMenuOpen
}

function activate(id: string) {
  const win = desktop.windows.find((item) => item.id === id)
  if (!win) return
  if (desktop.activeId === id && !win.minimized) {
    if (desktop.isMobile) desktop.goHome()
    else desktop.minimizeWindow(id)
    return
  }
  desktop.focusWindow(id)
}

function openWallpaper() {
  desktop.startMenuOpen = false
  desktop.wallpaperOpen = true
}

async function toggleFullscreen() {
  try {
    if (!document.fullscreenElement) {
      await document.documentElement.requestFullscreen()
    } else {
      await document.exitFullscreen()
    }
  } catch {
    ui.notify('warning', t('desktop.fullscreenFailed'))
  }
}

function exitDesktop() {
  desktop.startMenuOpen = false
  desktop.wallpaperOpen = false
  void router.push('/')
}

function onFullscreenChange() {
  fullscreen.value = Boolean(document.fullscreenElement)
}

onMounted(() => {
  clockTimer = window.setInterval(() => {
    now.value = new Date()
  }, 20000)
  document.addEventListener('fullscreenchange', onFullscreenChange)
  onFullscreenChange()
})

onBeforeUnmount(() => {
  window.clearInterval(clockTimer)
  document.removeEventListener('fullscreenchange', onFullscreenChange)
})
</script>

<template>
  <nav class="taskbar" :class="{ 'taskbar--mobile': desktop.isMobile }" :aria-label="t('desktop.taskbar')">
    <button
      class="taskbar__start"
      :class="{ 'taskbar__start--open': desktop.startMenuOpen }"
      type="button"
      :title="t('desktop.start')"
      @click="toggleStart"
    >
      <Icon name="grid" :size="18" />
      <span class="taskbar__start-label">{{ t('desktop.start') }}</span>
    </button>

    <div class="taskbar__apps">
      <button
        v-for="item in running"
        :key="item.win.id"
        class="taskbar__app"
        :class="{
          'taskbar__app--active': desktop.activeId === item.win.id,
          'taskbar__app--min': item.win.minimized,
        }"
        type="button"
        :title="t(item.win.titleKey)"
        @click="activate(item.win.id)"
      >
        <Icon :name="item.win.icon" :size="16" />
        <span class="taskbar__app-label">{{ t(item.win.titleKey) }}</span>
      </button>
    </div>

    <div class="taskbar__spacer" />

    <div class="taskbar__clock" :title="date">
      <strong>{{ time }}</strong>
      <small>{{ date }}</small>
    </div>

    <div class="taskbar__actions">
      <button type="button" :title="t('desktop.wallpaper.title')" @click="openWallpaper">
        <Icon name="image" :size="16" />
      </button>
      <button type="button" :title="ui.themeTitle" @click="ui.cycleTheme">
        <Icon :name="ui.themeIcon" :size="16" />
      </button>
      <button
        type="button"
        :title="t(fullscreen ? 'desktop.exitFullscreen' : 'desktop.fullscreen')"
        @click="toggleFullscreen"
      >
        <Icon :name="fullscreen ? 'shrink' : 'expand'" :size="16" />
      </button>
      <button type="button" :title="t('desktop.exit')" @click="exitDesktop">
        <Icon name="logout" :size="16" />
      </button>
    </div>
  </nav>
</template>

<style scoped>
.taskbar {
  position: absolute;
  left: 0;
  right: 0;
  bottom: 0;
  z-index: 9000;
  display: flex;
  align-items: center;
  gap: 6px;
  height: var(--desktop-taskbar-h, 58px);
  padding: 0 10px env(safe-area-inset-bottom, 0px);
  border-top: 1px solid rgba(148, 163, 184, 0.16);
  background: rgba(9, 14, 21, 0.78);
  backdrop-filter: blur(22px) saturate(1.25);
  -webkit-backdrop-filter: blur(22px) saturate(1.25);
  box-shadow: 0 -12px 40px rgba(0, 0, 0, 0.32);
  user-select: none;
}

.taskbar__start,
.taskbar__app,
.taskbar__actions button {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  height: 38px;
  padding: 0 11px;
  border: 1px solid transparent;
  border-radius: 9px;
  background: transparent;
  color: var(--text);
  cursor: pointer;
  font-size: 12px;
  white-space: nowrap;
}

.taskbar__start {
  color: var(--accent);
  border-color: rgba(var(--accent-rgb), 0.24);
  background: rgba(var(--accent-rgb), 0.08);
}

.taskbar__start:hover,
.taskbar__start--open {
  background: rgba(var(--accent-rgb), 0.16);
  border-color: rgba(var(--accent-rgb), 0.4);
}

.taskbar__start-label {
  font-weight: 620;
}

.taskbar__apps {
  display: flex;
  align-items: center;
  gap: 3px;
  min-width: 0;
  overflow: hidden;
}

.taskbar__app {
  position: relative;
  max-width: 190px;
  color: var(--muted);
  border-color: transparent;
}

.taskbar__app:hover {
  background: rgba(148, 163, 184, 0.12);
  color: var(--text);
}

.taskbar__app--active {
  background: rgba(148, 163, 184, 0.14);
  border-color: var(--border-strong);
  color: var(--text);
}

.taskbar__app--active::after {
  content: '';
  position: absolute;
  left: 50%;
  bottom: 5px;
  width: 16px;
  height: 2px;
  border-radius: 2px;
  background: var(--accent);
  transform: translateX(-50%);
}

.taskbar__app--min {
  opacity: 0.62;
}

.taskbar__app-label {
  overflow: hidden;
  text-overflow: ellipsis;
}

.taskbar__spacer {
  flex: 1;
}

.taskbar__clock {
  display: flex;
  flex-direction: column;
  align-items: flex-end;
  gap: 1px;
  padding: 0 10px;
  color: var(--muted);
  line-height: 1.15;
  white-space: nowrap;
}

.taskbar__clock strong {
  color: var(--text);
  font-size: 12px;
  font-weight: 620;
  font-variant-numeric: tabular-nums;
}

.taskbar__clock small {
  font-size: 9.5px;
}

.taskbar__actions {
  display: flex;
  align-items: center;
  gap: 2px;
}

.taskbar__actions button {
  width: 34px;
  padding: 0;
  justify-content: center;
  color: var(--muted);
}

.taskbar__actions button:hover {
  background: rgba(148, 163, 184, 0.14);
  color: var(--text);
}

@media (max-width: 767px) {
  .taskbar {
    justify-content: center;
    gap: 4px;
    padding: 0 8px;
    background: rgba(9, 14, 21, 0.86);
  }

  .taskbar__start {
    padding: 0 10px;
  }

  .taskbar__start-label,
  .taskbar__app-label,
  .taskbar__clock small {
    display: none;
  }

  .taskbar__apps {
    max-width: 44vw;
  }

  .taskbar__app {
    padding: 0 9px;
  }

  .taskbar__clock {
    display: none;
  }

  .taskbar__actions button:nth-child(2) {
    display: none;
  }
}
</style>
