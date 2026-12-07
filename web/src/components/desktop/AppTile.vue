<script setup lang="ts">
import { computed } from 'vue'
import Icon from '../Icon.vue'
import { useI18nStore } from '../../stores/i18n'
import type { DesktopApp } from '../../apps/registry'

const props = defineProps<{ app: DesktopApp; compact?: boolean }>()
const emit = defineEmits<{ open: [app: DesktopApp] }>()
const i18n = useI18nStore()
const t = i18n.t

const label = computed(() => t(props.app.titleKey))
</script>

<template>
  <button
    class="app-tile"
    :class="{ 'app-tile--compact': compact, 'app-tile--soon': app.comingSoon }"
    :style="{ '--tile-accent': app.accent }"
    :title="label"
    type="button"
    @click="emit('open', app)"
  >
    <span class="app-tile__icon">
      <Icon :name="app.icon" :size="compact ? 20 : 23" />
    </span>
    <span class="app-tile__label">{{ label }}</span>
    <span v-if="app.comingSoon" class="app-tile__soon">{{ t('desktop.comingSoon.short') }}</span>
  </button>
</template>

<style scoped>
.app-tile {
  --tile-accent: var(--accent);
  position: relative;
  display: flex;
  flex-direction: column;
  align-items: center;
  gap: 8px;
  width: 96px;
  padding: 10px 6px 9px;
  border: 1px solid transparent;
  border-radius: 14px;
  background: transparent;
  color: var(--text);
  cursor: pointer;
  text-align: center;
  touch-action: manipulation;
  transition: background 0.15s ease, border-color 0.15s ease, transform 0.15s ease;
}

.app-tile:hover {
  background: rgba(148, 163, 184, 0.1);
  border-color: var(--border);
}

.app-tile:active {
  transform: scale(0.97);
}

.app-tile:focus-visible {
  outline: 2px solid var(--tile-accent);
  outline-offset: 2px;
}

.app-tile__icon {
  display: grid;
  place-items: center;
  width: 48px;
  height: 48px;
  border-radius: 14px;
  color: var(--tile-accent);
  background:
    linear-gradient(145deg, color-mix(in srgb, var(--tile-accent) 26%, transparent), transparent 72%),
    rgba(10, 16, 24, 0.62);
  border: 1px solid color-mix(in srgb, var(--tile-accent) 30%, transparent);
  box-shadow:
    inset 0 1px 0 rgba(255, 255, 255, 0.08),
    0 8px 20px rgba(0, 0, 0, 0.24);
  transition: transform 0.15s ease, box-shadow 0.15s ease;
}

.app-tile:hover .app-tile__icon {
  transform: translateY(-1px);
  box-shadow:
    inset 0 1px 0 rgba(255, 255, 255, 0.1),
    0 12px 26px rgba(0, 0, 0, 0.3);
}

.app-tile__label {
  max-width: 100%;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: 11px;
  font-weight: 560;
  color: var(--text);
  text-shadow: 0 1px 8px rgba(0, 0, 0, 0.55);
}

.app-tile--compact {
  width: 84px;
  gap: 6px;
  padding: 8px 4px;
}

.app-tile--compact .app-tile__icon {
  width: 42px;
  height: 42px;
  border-radius: 12px;
}

.app-tile--compact .app-tile__label {
  font-size: 10.5px;
}

.app-tile__soon {
  position: absolute;
  top: 6px;
  right: 10px;
  padding: 1px 5px;
  border-radius: 999px;
  background: rgba(var(--warn-rgb), 0.16);
  color: var(--warn);
  font-size: 8px;
  font-weight: 700;
  letter-spacing: 0.04em;
  text-transform: uppercase;
}

@media (max-width: 767px) {
  .app-tile,
  .app-tile--compact {
    width: 100%;
    padding: 10px 4px;
  }

  .app-tile__icon,
  .app-tile--compact .app-tile__icon {
    width: 52px;
    height: 52px;
    border-radius: 15px;
  }

  .app-tile__label,
  .app-tile--compact .app-tile__label {
    font-size: 11px;
  }
}
</style>
