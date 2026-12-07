<script setup lang="ts">
import { computed } from 'vue'
import Icon from '../components/Icon.vue'
import { useI18nStore } from '../stores/i18n'
import type { DesktopApp } from './registry'

const props = defineProps<{ app: DesktopApp }>()
const i18n = useI18nStore()
const t = i18n.t

const title = computed(() => t(props.app.titleKey))
const description = computed(() => t(`desktop.comingSoon.${props.app.id}`))
const accent = computed(() => props.app.accent)
</script>

<template>
  <div class="soon">
    <div class="soon__glyph" :style="{ '--soon-accent': accent }">
      <Icon :name="app.icon" :size="38" />
    </div>
    <span class="soon__badge">{{ t('desktop.comingSoon.badge') }}</span>
    <h3>{{ title }}</h3>
    <p>{{ description }}</p>
    <div class="soon__note">
      <Icon name="spark" :size="15" />
      <span>{{ t('desktop.comingSoon.note') }}</span>
    </div>
  </div>
</template>

<style scoped>
.soon {
  height: 100%;
  min-height: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 28px;
  text-align: center;
  background:
    radial-gradient(500px 260px at 50% 0%, rgba(var(--accent-rgb), 0.06), transparent 70%),
    var(--panel-soft);
}

.soon__glyph {
  display: grid;
  place-items: center;
  width: 76px;
  height: 76px;
  border-radius: 22px;
  color: var(--soon-accent);
  background: color-mix(in srgb, var(--soon-accent) 14%, transparent);
  border: 1px solid color-mix(in srgb, var(--soon-accent) 34%, transparent);
  box-shadow: 0 18px 50px color-mix(in srgb, var(--soon-accent) 18%, transparent);
}

.soon__badge {
  margin-top: 4px;
  padding: 3px 9px;
  border-radius: 999px;
  border: 1px solid rgba(var(--warn-rgb), 0.35);
  background: rgba(var(--warn-rgb), 0.1);
  color: var(--warn);
  font-size: 10px;
  font-weight: 700;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}

.soon h3 {
  margin: 2px 0 0;
  color: var(--text-strong);
  font-size: 20px;
  letter-spacing: -0.02em;
}

.soon p {
  margin: 0;
  max-width: 460px;
  color: var(--muted);
  font-size: 13px;
  line-height: 1.7;
}

.soon__note {
  display: inline-flex;
  align-items: center;
  gap: 7px;
  margin-top: 6px;
  padding: 7px 12px;
  border: 1px solid var(--border);
  border-radius: 9px;
  background: var(--panel);
  color: var(--faint);
  font-size: 11px;
}
</style>
