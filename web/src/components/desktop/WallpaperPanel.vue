<script setup lang="ts">
import { computed, ref } from 'vue'
import Icon from '../Icon.vue'
import { useDesktopStore, WALLPAPERS } from '../../stores/desktop'
import { useI18nStore } from '../../stores/i18n'
import { useUiStore } from '../../stores/ui'

const desktop = useDesktopStore()
const i18n = useI18nStore()
const ui = useUiStore()
const t = i18n.t

const fileRef = ref<HTMLInputElement | null>(null)
const MAX_IMAGE_BYTES = 2.5 * 1024 * 1024

const selectedId = computed(() =>
  desktop.prefs.customImage ? 'custom' : desktop.prefs.wallpaperId,
)

function close() {
  desktop.wallpaperOpen = false
}

function choose(id: string) {
  desktop.setWallpaper(id)
}

function openFile() {
  fileRef.value?.click()
}

function onFile(event: Event) {
  const input = event.target as HTMLInputElement
  const file = input.files?.[0]
  input.value = ''
  if (!file) return
  if (!file.type.startsWith('image/')) {
    ui.notify('warning', t('desktop.wallpaper.invalid'))
    return
  }
  if (file.size > MAX_IMAGE_BYTES) {
    ui.notify('warning', t('desktop.wallpaper.tooLarge'))
    return
  }
  const reader = new FileReader()
  reader.onload = () => {
    if (typeof reader.result === 'string') desktop.setCustomWallpaper(reader.result)
  }
  reader.onerror = () => ui.notify('error', t('desktop.wallpaper.readFailed'))
  reader.readAsDataURL(file)
}

function reset() {
  desktop.resetWallpaper()
}

function presetStyle(preset: (typeof WALLPAPERS)[number]) {
  return preset.kind === 'gradient'
    ? { backgroundImage: preset.value }
    : { backgroundColor: preset.value }
}
</script>

<template>
  <div class="wall-scrim" @pointerdown.self="close">
    <section class="wall" :class="{ 'wall--mobile': desktop.isMobile }" @pointerdown.stop>
      <header class="wall__head">
        <div>
          <span class="wall__eyebrow">{{ t('desktop.wallpaper.eyebrow') }}</span>
          <h2>{{ t('desktop.wallpaper.title') }}</h2>
        </div>
        <button class="wall__close" type="button" :aria-label="t('desktop.wallpaper.done')" @click="close">
          <Icon name="close" :size="16" />
        </button>
      </header>

      <div class="wall__body">
        <h3>{{ t('desktop.wallpaper.presets') }}</h3>
        <div class="wall__presets">
          <button
            v-for="preset in WALLPAPERS"
            :key="preset.id"
            class="wall__preset"
            :class="{ 'wall__preset--active': selectedId === preset.id }"
            type="button"
            :title="t(preset.nameKey)"
            @click="choose(preset.id)"
          >
            <span class="wall__swatch" :style="presetStyle(preset)" />
            <span>{{ t(preset.nameKey) }}</span>
          </button>
          <button
            v-if="desktop.prefs.customImage"
            class="wall__preset wall__preset--active"
            type="button"
            @click="desktop.setCustomWallpaper(desktop.prefs.customImage)"
          >
            <span
              class="wall__swatch"
              :style="{ backgroundImage: `url(${desktop.prefs.customImage})`, backgroundSize: 'cover' }"
            />
            <span>{{ t('desktop.wallpaper.custom') }}</span>
          </button>
        </div>

        <div class="wall__row">
          <button class="button button--sm" type="button" @click="openFile">
            <Icon name="upload" :size="14" />
            {{ t('desktop.wallpaper.upload') }}
          </button>
          <input
            ref="fileRef"
            class="wall__file"
            type="file"
            accept="image/*"
            @change="onFile"
          />
          <button class="button button--sm button--ghost" type="button" @click="reset">
            <Icon name="refresh" :size="14" />
            {{ t('desktop.wallpaper.reset') }}
          </button>
        </div>

        <div class="wall__controls">
          <label class="wall__control">
            <span>{{ t('desktop.wallpaper.fit') }}</span>
            <select v-model="desktop.prefs.fit">
              <option value="cover">{{ t('desktop.wallpaper.cover') }}</option>
              <option value="contain">{{ t('desktop.wallpaper.contain') }}</option>
            </select>
          </label>
          <label class="wall__control">
            <span>{{ t('desktop.wallpaper.dim') }} · {{ desktop.prefs.dim }}%</span>
            <input v-model.number="desktop.prefs.dim" type="range" min="0" max="70" step="2" />
          </label>
          <label class="wall__control">
            <span>{{ t('desktop.wallpaper.blur') }} · {{ desktop.prefs.blur }}px</span>
            <input v-model.number="desktop.prefs.blur" type="range" min="0" max="24" step="1" />
          </label>
        </div>
      </div>

      <footer class="wall__foot">
        <span>{{ t('desktop.wallpaper.hint') }}</span>
        <button class="button button--primary button--sm" type="button" @click="close">
          {{ t('desktop.wallpaper.done') }}
        </button>
      </footer>
    </section>
  </div>
</template>

<style scoped>
.wall-scrim {
  position: absolute;
  inset: 0;
  z-index: 9200;
  display: grid;
  place-items: center;
  padding: 20px;
  background: rgba(2, 5, 9, 0.44);
  backdrop-filter: blur(4px);
}

.wall {
  display: flex;
  flex-direction: column;
  width: min(620px, calc(100vw - 40px));
  max-height: min(680px, calc(100vh - 80px));
  overflow: hidden;
  border: 1px solid var(--border-strong);
  border-radius: 16px;
  background: var(--panel);
  box-shadow: 0 34px 90px rgba(0, 0, 0, 0.5);
  color: var(--text);
  animation: wall-in 0.16s ease both;
}

.wall__head {
  display: flex;
  align-items: flex-start;
  justify-content: space-between;
  padding: 16px 16px 12px;
  border-bottom: 1px solid var(--border);
}

.wall__eyebrow {
  color: var(--faint);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.12em;
  text-transform: uppercase;
}

.wall__head h2 {
  margin: 3px 0 0;
  font-size: 19px;
  letter-spacing: -0.02em;
}

.wall__close {
  display: grid;
  place-items: center;
  width: 30px;
  height: 30px;
  border: 0;
  border-radius: 8px;
  background: transparent;
  color: var(--muted);
  cursor: pointer;
}

.wall__close:hover {
  background: var(--panel-hover);
  color: var(--text);
}

.wall__body {
  flex: 1;
  min-height: 0;
  overflow-y: auto;
  padding: 14px 16px 18px;
}

.wall__body h3 {
  margin: 0 0 8px;
  color: var(--faint);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.1em;
  text-transform: uppercase;
}

.wall__presets {
  display: grid;
  grid-template-columns: repeat(3, minmax(0, 1fr));
  gap: 8px;
}

.wall__preset {
  display: flex;
  flex-direction: column;
  gap: 6px;
  padding: 6px;
  border: 1px solid var(--border);
  border-radius: 10px;
  background: var(--panel-soft);
  color: var(--muted);
  font-size: 10.5px;
  cursor: pointer;
  text-align: left;
}

.wall__preset:hover {
  border-color: var(--border-strong);
  color: var(--text);
}

.wall__preset--active {
  border-color: rgba(var(--accent-rgb), 0.6);
  box-shadow: 0 0 0 1px rgba(var(--accent-rgb), 0.25);
  color: var(--text);
}

.wall__swatch {
  display: block;
  height: 64px;
  border-radius: 7px;
  border: 1px solid rgba(255, 255, 255, 0.06);
  background-position: center;
  background-size: cover;
}

.wall__row {
  display: flex;
  align-items: center;
  gap: 8px;
  margin-top: 14px;
  flex-wrap: wrap;
}

.wall__file {
  display: none;
}

.wall__controls {
  display: grid;
  grid-template-columns: 1fr 1fr;
  gap: 10px 14px;
  margin-top: 16px;
}

.wall__control {
  display: flex;
  flex-direction: column;
  gap: 6px;
  color: var(--muted);
  font-size: 11px;
}

.wall__control select {
  height: 32px;
  padding: 0 8px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 12px;
}

.wall__control input[type='range'] {
  width: 100%;
  accent-color: var(--accent);
}

.wall__control:last-child {
  grid-column: span 2;
}

.wall__foot {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 12px;
  padding: 11px 16px;
  border-top: 1px solid var(--border);
  background: var(--panel-soft);
  color: var(--faint);
  font-size: 10.5px;
}

@keyframes wall-in {
  from {
    opacity: 0;
    transform: translateY(8px) scale(0.99);
  }
  to {
    opacity: 1;
    transform: translateY(0) scale(1);
  }
}

@media (max-width: 767px) {
  .wall-scrim {
    padding: 0;
  }

  .wall {
    width: 100%;
    height: 100%;
    max-height: none;
    border-radius: 0;
    border: 0;
  }

  .wall__presets {
    grid-template-columns: repeat(2, minmax(0, 1fr));
  }

  .wall__controls {
    grid-template-columns: 1fr;
  }

  .wall__control:last-child {
    grid-column: auto;
  }

  .wall__body {
    padding-bottom: calc(18px + env(safe-area-inset-bottom, 0px));
  }
}
</style>
