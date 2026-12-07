<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, type CSSProperties } from 'vue'
import { useRouter } from 'vue-router'
import AppTile from '../components/desktop/AppTile.vue'
import DesktopTaskbar from '../components/desktop/DesktopTaskbar.vue'
import StartMenu from '../components/desktop/StartMenu.vue'
import WallpaperPanel from '../components/desktop/WallpaperPanel.vue'
import WindowFrame from '../components/desktop/WindowFrame.vue'
import Icon from '../components/Icon.vue'
import { useAuthStore } from '../stores/auth'
import { useDesktopStore } from '../stores/desktop'
import { useI18nStore } from '../stores/i18n'
import { canOpenApp, DESKTOP_APPS, type DesktopApp } from '../apps/registry'

defineOptions({ name: 'DesktopView' })

const auth = useAuthStore()
const desktop = useDesktopStore()
const i18n = useI18nStore()
const router = useRouter()
const t = i18n.t

const contextMenu = ref<{ x: number; y: number } | null>(null)
const now = ref(new Date())
let clockTimer: number | undefined

const authLike = computed(() => ({
  user: auth.user ? { role: auth.user.role } : null,
  moduleEnabled: auth.moduleEnabled,
  canAdminUsers: auth.canAdminUsers,
  canAdminSettings: auth.canAdminSettings,
  can: auth.can,
}))

const visibleApps = computed(() => DESKTOP_APPS.filter((app) => canOpenApp(app, authLike.value)))

const pinnedApps = computed(() => {
  const pinned = visibleApps.value.filter((app) => app.pinned)
  return pinned.length ? pinned : visibleApps.value
})

const wallpaperLayerStyle = computed<CSSProperties>(() => ({
  ...desktop.wallpaperStyle,
  filter: desktop.prefs.blur > 0 ? `blur(${desktop.prefs.blur}px)` : undefined,
  transform: desktop.prefs.blur > 0 ? 'scale(1.06)' : undefined,
}))

const timeText = computed(() =>
  now.value.toLocaleTimeString(i18n.locale, { hour: '2-digit', minute: '2-digit' }),
)
const dateText = computed(() =>
  now.value.toLocaleDateString(i18n.locale, { weekday: 'long', month: 'short', day: 'numeric' }),
)

function isWindowVisible(win: { id: string; minimized: boolean }) {
  if (desktop.isMobile) return desktop.activeId === win.id && !win.minimized
  return !win.minimized
}

function openApp(app: DesktopApp) {
  desktop.openApp(app)
  contextMenu.value = null
}

function openById(id: string) {
  const app = visibleApps.value.find((item) => item.id === id)
  if (app) openApp(app)
}

function hasApp(id: string) {
  return visibleApps.value.some((item) => item.id === id)
}

function onContextMenu(event: MouseEvent) {
  const target = event.target as HTMLElement
  if (target.closest('.win, .app-tile, .taskbar, .start, .wall, .ctx, .menu-scrim, .wall-scrim')) return
  event.preventDefault()
  const width = 214
  const height = 208
  contextMenu.value = {
    x: Math.min(event.clientX, window.innerWidth - width - 8),
    y: Math.min(event.clientY, window.innerHeight - height - 8),
  }
}

function onDesktopPointerDown(event: PointerEvent) {
  if (!contextMenu.value) return
  const target = event.target as HTMLElement
  if (!target.closest('.ctx')) contextMenu.value = null
}

function onKeydown(event: KeyboardEvent) {
  if (event.key !== 'Escape') return
  if (contextMenu.value) {
    contextMenu.value = null
    return
  }
  if (desktop.wallpaperOpen) {
    desktop.wallpaperOpen = false
    return
  }
  if (desktop.startMenuOpen) desktop.startMenuOpen = false
}

function exitDesktop() {
  contextMenu.value = null
  void router.push('/')
}

function onResize() {
  desktop.clampAll()
}

onMounted(() => {
  desktop.hydrateLayout(
    auth.user?.id ?? 'anon',
    visibleApps.value.map((item) => item.id),
  )
  desktop.clampAll()
  desktop.startMenuOpen = false
  desktop.wallpaperOpen = false
  clockTimer = window.setInterval(() => {
    now.value = new Date()
  }, 20000)
  window.addEventListener('resize', onResize)
  window.addEventListener('keydown', onKeydown)
})

onBeforeUnmount(() => {
  window.clearInterval(clockTimer)
  window.removeEventListener('resize', onResize)
  window.removeEventListener('keydown', onKeydown)
})
</script>

<template>
  <div v-if="!auth.canUseDesktop" class="desktop-locked">
    <div class="desktop-locked__card">
      <span class="desktop-locked__icon"><Icon name="lock" :size="30" /></span>
      <h1>{{ t('desktop.noAccess.title') }}</h1>
      <p>{{ t('desktop.noAccess.body') }}</p>
      <button class="button button--primary" type="button" @click="router.push('/')">
        {{ t('desktop.noAccess.back') }}
      </button>
    </div>
  </div>

  <div
    v-else
    class="desktop"
    :class="{ 'desktop--mobile': desktop.isMobile }"
    @contextmenu="onContextMenu"
    @pointerdown="onDesktopPointerDown"
  >
    <div class="desktop__bg" :style="wallpaperLayerStyle" />
    <div class="desktop__dim" :style="{ opacity: desktop.prefs.dim / 100 }" />
    <div class="desktop__grid" />

    <div class="desktop__content">
      <div v-if="desktop.isMobile && !desktop.activeWindow" class="mobile-home">
        <header class="mobile-home__head">
          <div>
            <span class="mobile-home__brand">uvscope</span>
            <h1>{{ t('desktop.title') }}</h1>
          </div>
          <div class="mobile-home__clock">
            <strong>{{ timeText }}</strong>
            <small>{{ dateText }}</small>
          </div>
        </header>
        <div class="mobile-home__grid">
          <AppTile v-for="app in visibleApps" :key="app.id" :app="app" @open="openApp" />
        </div>
        <p class="mobile-home__hint">{{ t('desktop.mobile.hint') }}</p>
      </div>

      <div v-if="!desktop.isMobile" class="desktop__icons">
        <AppTile
          v-for="app in pinnedApps"
          :key="app.id"
          :app="app"
          compact
          @open="openApp"
        />
      </div>

      <div class="desktop__windows">
        <WindowFrame
          v-for="win in desktop.windows"
          v-show="isWindowVisible(win)"
          :key="win.id"
          :win="win"
        />
      </div>
    </div>

    <DesktopTaskbar />
    <StartMenu v-if="desktop.startMenuOpen" />
    <WallpaperPanel v-if="desktop.wallpaperOpen" />

    <div
      v-if="contextMenu"
      class="ctx"
      :style="{ left: `${contextMenu.x}px`, top: `${contextMenu.y}px` }"
      @pointerdown.stop
    >
      <button v-if="hasApp('terminal')" type="button" @click="openById('terminal')">
        <Icon name="terminal" :size="15" />{{ t('nav.terminal') }}
      </button>
      <button v-if="hasApp('files')" type="button" @click="openById('files')">
        <Icon name="folder" :size="15" />{{ t('app.files') }}
      </button>
      <button type="button" @click="desktop.wallpaperOpen = true; contextMenu = null">
        <Icon name="image" :size="15" />{{ t('desktop.wallpaper.title') }}
      </button>
      <div class="ctx__sep" />
      <button v-if="hasApp('settings')" type="button" @click="openById('settings')">
        <Icon name="settings" :size="15" />{{ t('nav.settings') }}
      </button>
      <button type="button" class="ctx__danger" @click="exitDesktop">
        <Icon name="logout" :size="15" />{{ t('desktop.exit') }}
      </button>
    </div>
  </div>
</template>

<style scoped>
.desktop {
  --desktop-taskbar-h: calc(58px + env(safe-area-inset-bottom, 0px));
  position: fixed;
  inset: 0;
  overflow: hidden;
  background: #05080d;
  color: var(--text);
  user-select: none;
  -webkit-tap-highlight-color: transparent;
}

.desktop-locked {
  position: fixed;
  inset: 0;
  display: grid;
  place-items: center;
  padding: 24px;
  background:
    radial-gradient(900px 600px at 50% 20%, rgba(var(--accent-rgb), 0.08), transparent 65%),
    #05080d;
}

.desktop-locked__card {
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 12px;
  max-width: 460px;
  padding: 34px 30px;
  border: 1px solid var(--border-strong);
  border-radius: 18px;
  background: var(--panel);
  color: var(--muted);
  text-align: center;
  box-shadow: 0 30px 80px rgba(0, 0, 0, 0.45);
}

.desktop-locked__icon {
  display: grid;
  place-items: center;
  width: 64px;
  height: 64px;
  border-radius: 18px;
  color: var(--accent);
  background: rgba(var(--accent-rgb), 0.1);
  border: 1px solid rgba(var(--accent-rgb), 0.26);
}

.desktop-locked__card h1 {
  margin: 0;
  color: var(--text-strong);
  font-size: 22px;
  letter-spacing: -0.03em;
}

.desktop-locked__card p {
  margin: 0 0 6px;
  font-size: 13px;
  line-height: 1.7;
}

.desktop__bg {
  position: absolute;
  inset: -2%;
  background-position: center;
  background-repeat: no-repeat;
  transition: filter 0.25s ease, transform 0.25s ease, background 0.3s ease;
  will-change: filter, transform;
}

.desktop__dim {
  position: absolute;
  inset: 0;
  background: #000;
  pointer-events: none;
  transition: opacity 0.2s ease;
}

.desktop__grid {
  position: absolute;
  inset: 0;
  pointer-events: none;
  opacity: 0.5;
  background-image:
    linear-gradient(rgba(148, 163, 184, 0.045) 1px, transparent 1px),
    linear-gradient(90deg, rgba(148, 163, 184, 0.045) 1px, transparent 1px);
  background-size: 48px 48px;
  mask-image: radial-gradient(900px 600px at 50% 40%, #000 20%, transparent 78%);
}

.desktop__content {
  position: absolute;
  inset: 0 0 var(--desktop-taskbar-h, 58px) 0;
}

.desktop__icons {
  position: absolute;
  top: 16px;
  left: 16px;
  display: grid;
  grid-template-columns: repeat(auto-fill, 84px);
  gap: 4px;
  max-height: calc(100% - 32px);
  align-content: start;
}

.desktop__windows {
  position: absolute;
  inset: 0;
  pointer-events: none;
}

.ctx {
  position: absolute;
  z-index: 9600;
  display: flex;
  flex-direction: column;
  min-width: 206px;
  padding: 5px;
  border: 1px solid var(--border-strong);
  border-radius: 10px;
  background: rgba(12, 18, 27, 0.96);
  backdrop-filter: blur(22px) saturate(1.3);
  -webkit-backdrop-filter: blur(22px) saturate(1.3);
  box-shadow: 0 22px 60px rgba(0, 0, 0, 0.5);
  animation: ctx-in 0.12s ease both;
}

.ctx button {
  display: flex;
  align-items: center;
  gap: 9px;
  height: 32px;
  padding: 0 10px;
  border: 0;
  border-radius: 7px;
  background: transparent;
  color: var(--text);
  font-size: 12px;
  text-align: left;
  cursor: pointer;
}

.ctx button:hover {
  background: var(--panel-hover);
}

.ctx__sep {
  height: 1px;
  margin: 4px 6px;
  background: var(--border);
}

.ctx__danger {
  color: var(--danger) !important;
}

.ctx__danger:hover {
  background: rgba(var(--danger-rgb), 0.12) !important;
}

.mobile-home {
  position: absolute;
  inset: 0;
  overflow-y: auto;
  padding: calc(18px + env(safe-area-inset-top, 0px)) 16px 22px;
}

.mobile-home__head {
  display: flex;
  align-items: flex-end;
  justify-content: space-between;
  gap: 12px;
  margin-bottom: 20px;
}

.mobile-home__brand {
  color: var(--faint);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.16em;
  text-transform: uppercase;
}

.mobile-home__head h1 {
  margin: 2px 0 0;
  font-size: 24px;
  font-weight: 700;
  letter-spacing: -0.03em;
  color: var(--text-strong);
  text-shadow: 0 2px 18px rgba(0, 0, 0, 0.45);
}

.mobile-home__clock {
  display: flex;
  flex-direction: column;
  align-items: flex-end;
  gap: 1px;
  color: rgba(231, 238, 247, 0.82);
  text-shadow: 0 1px 12px rgba(0, 0, 0, 0.5);
}

.mobile-home__clock strong {
  font-size: 22px;
  font-weight: 640;
  font-variant-numeric: tabular-nums;
}

.mobile-home__clock small {
  font-size: 10px;
  opacity: 0.72;
}

.mobile-home__grid {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 8px;
}

.mobile-home__hint {
  margin: 22px 0 0;
  text-align: center;
  color: rgba(231, 238, 247, 0.5);
  font-size: 10.5px;
}

@keyframes ctx-in {
  from {
    opacity: 0;
    transform: scale(0.98);
  }
  to {
    opacity: 1;
    transform: scale(1);
  }
}

@media (max-width: 767px) {
  .desktop__icons {
    top: 12px;
    left: 12px;
    grid-template-columns: repeat(auto-fill, 78px);
  }
}
</style>
