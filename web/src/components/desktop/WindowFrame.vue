<script setup lang="ts">
import { computed } from 'vue'
import AppHost from './AppHost.vue'
import Icon from '../Icon.vue'
import { useDesktopStore } from '../../stores/desktop'
import { useI18nStore } from '../../stores/i18n'
import { findDesktopApp } from '../../apps/registry'
import type { DesktopWindow } from '../../stores/desktop'

const props = defineProps<{ win: DesktopWindow }>()
const desktop = useDesktopStore()
const i18n = useI18nStore()
const t = i18n.t

const app = computed(() => findDesktopApp(props.win.appId))
const title = computed(() => t(props.win.titleKey))
const active = computed(() => desktop.activeId === props.win.id)
const style = computed(() => {
  if (desktop.isMobile || props.win.maximized) return { zIndex: props.win.z }
  return {
    left: `${props.win.x}px`,
    top: `${props.win.y}px`,
    width: `${props.win.w}px`,
    height: `${props.win.h}px`,
    zIndex: props.win.z,
  }
})

function focus() {
  if (desktop.activeId !== props.win.id) desktop.focusWindow(props.win.id)
}

function startDrag(event: PointerEvent) {
  if (desktop.isMobile || props.win.maximized) return
  if ((event.target as HTMLElement).closest('button, select, input, textarea')) return
  event.preventDefault()
  focus()
  const startX = event.clientX
  const startY = event.clientY
  const originX = props.win.x
  const originY = props.win.y
  const move = (moveEvent: PointerEvent) => {
    desktop.moveWindow(
      props.win.id,
      originX + moveEvent.clientX - startX,
      originY + moveEvent.clientY - startY,
    )
  }
  const stop = () => {
    window.removeEventListener('pointermove', move)
    window.removeEventListener('pointerup', stop)
    window.removeEventListener('pointercancel', stop)
  }
  window.addEventListener('pointermove', move)
  window.addEventListener('pointerup', stop)
  window.addEventListener('pointercancel', stop)
}

function startResize(event: PointerEvent) {
  if (desktop.isMobile || props.win.maximized) return
  event.preventDefault()
  event.stopPropagation()
  focus()
  const startX = event.clientX
  const startY = event.clientY
  const originW = props.win.w
  const originH = props.win.h
  const move = (moveEvent: PointerEvent) => {
    desktop.resizeWindow(
      props.win.id,
      originW + moveEvent.clientX - startX,
      originH + moveEvent.clientY - startY,
    )
  }
  const stop = () => {
    window.removeEventListener('pointermove', move)
    window.removeEventListener('pointerup', stop)
    window.removeEventListener('pointercancel', stop)
  }
  window.addEventListener('pointermove', move)
  window.addEventListener('pointerup', stop)
  window.addEventListener('pointercancel', stop)
}
</script>

<template>
  <article
    class="win"
    :class="{
      'win--active': active,
      'win--maximized': win.maximized,
      'win--mobile': desktop.isMobile,
    }"
    :style="style"
    role="dialog"
    :aria-label="title"
    @pointerdown="focus"
  >
    <header
      class="win__bar"
      @pointerdown="startDrag"
      @dblclick="!desktop.isMobile && desktop.toggleMaximize(win.id)"
    >
      <span class="win__icon"><Icon :name="win.icon" :size="14" /></span>
      <span class="win__title">{{ title }}</span>
      <div class="win__actions" @pointerdown.stop @dblclick.stop>
        <button
          v-if="desktop.isMobile"
          class="win__button"
          type="button"
          :aria-label="t('desktop.window.home')"
          :title="t('desktop.window.home')"
          @click="desktop.goHome()"
        >
          <Icon name="home" :size="15" />
        </button>
        <template v-else>
          <button
            class="win__button"
            type="button"
            :aria-label="t('desktop.window.minimize')"
            :title="t('desktop.window.minimize')"
            @click="desktop.minimizeWindow(win.id)"
          >
            <Icon name="minus" :size="15" />
          </button>
          <button
            class="win__button"
            type="button"
            :aria-label="t(win.maximized ? 'desktop.window.restore' : 'desktop.window.maximize')"
            :title="t(win.maximized ? 'desktop.window.restore' : 'desktop.window.maximize')"
            @click="desktop.toggleMaximize(win.id)"
          >
            <Icon :name="win.maximized ? 'restore' : 'maximize'" :size="13" />
          </button>
        </template>
        <button
          class="win__button win__button--close"
          type="button"
          :aria-label="t('desktop.window.close')"
          :title="t('desktop.window.close')"
          @click="desktop.closeWindow(win.id)"
        >
          <Icon name="close" :size="14" />
        </button>
      </div>
    </header>
    <div class="win__body">
      <AppHost v-if="app" :app="app" />
    </div>
    <div
      v-if="!desktop.isMobile && !win.maximized"
      class="win__resize"
      @pointerdown="startResize"
    />
  </article>
</template>

<style scoped>
.win {
  position: absolute;
  display: flex;
  flex-direction: column;
  min-width: 360px;
  min-height: 220px;
  overflow: hidden;
  border: 1px solid var(--border-strong);
  border-radius: 13px;
  background: var(--panel);
  box-shadow: 0 24px 70px rgba(0, 0, 0, 0.46), 0 2px 0 rgba(255, 255, 255, 0.03) inset;
  pointer-events: auto;
  transition: border-color 0.15s ease, box-shadow 0.15s ease;
}

.win--active {
  border-color: rgba(var(--accent-rgb), 0.42);
  box-shadow:
    0 28px 80px rgba(0, 0, 0, 0.55),
    0 0 0 1px rgba(var(--accent-rgb), 0.12),
    0 2px 0 rgba(255, 255, 255, 0.04) inset;
}

.win--maximized,
.win--mobile {
  inset: 0;
  width: auto;
  height: auto;
  border-radius: 0;
  border-left: 0;
  border-right: 0;
}

.win__bar {
  display: flex;
  align-items: center;
  gap: 8px;
  height: 40px;
  padding: 0 7px 0 12px;
  flex: 0 0 auto;
  border-bottom: 1px solid var(--border);
  background: linear-gradient(180deg, var(--panel-strong), var(--panel));
  cursor: grab;
  user-select: none;
  touch-action: none;
}

.win__bar:active {
  cursor: grabbing;
}

.win__icon {
  display: grid;
  place-items: center;
  color: var(--accent);
  flex: 0 0 auto;
}

.win__title {
  flex: 1;
  min-width: 0;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--text);
  font-size: 12px;
  font-weight: 620;
  letter-spacing: 0.01em;
}

.win__actions {
  display: flex;
  align-items: center;
  gap: 2px;
  flex: 0 0 auto;
}

.win__button {
  display: grid;
  place-items: center;
  width: 27px;
  height: 27px;
  border: 0;
  border-radius: 6px;
  background: transparent;
  color: var(--muted);
  cursor: pointer;
}

.win__button:hover {
  background: var(--panel-hover);
  color: var(--text);
}

.win__button--close:hover {
  background: rgba(var(--danger-rgb), 0.16);
  color: var(--danger);
}

.win__body {
  position: relative;
  flex: 1;
  min-height: 0;
  overflow: hidden;
  user-select: text;
}

.win__resize {
  position: absolute;
  right: 0;
  bottom: 0;
  width: 18px;
  height: 18px;
  cursor: nwse-resize;
  touch-action: none;
  background:
    linear-gradient(135deg, transparent 52%, var(--border-strong) 52%, var(--border-strong) 62%, transparent 62%),
    linear-gradient(135deg, transparent 70%, var(--border-strong) 70%, var(--border-strong) 78%, transparent 78%);
}

.win--mobile .win__bar {
  height: 50px;
  padding: 0 7px 0 14px;
  cursor: default;
  touch-action: auto;
}

.win--mobile .win__title {
  font-size: 13px;
}

.win--mobile .win__button {
  width: 34px;
  height: 34px;
}

@media (max-width: 767px) {
  .win {
    min-width: 0;
    min-height: 0;
  }
}
</style>
