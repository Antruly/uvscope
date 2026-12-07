<script setup lang="ts">
import { onBeforeUnmount, onMounted, ref, shallowRef, watch } from 'vue'
import type { Component } from 'vue'
import ComingSoonApp from '../../apps/ComingSoonApp.vue'
import Icon from '../Icon.vue'
import { useI18nStore } from '../../stores/i18n'
import type { DesktopApp } from '../../apps/registry'

const props = defineProps<{ app: DesktopApp }>()
const i18n = useI18nStore()
const t = i18n.t

const component = shallowRef<Component | null>(null)
const loading = ref(false)
const failed = ref('')
let disposed = false

async function load() {
  if (props.app.comingSoon || !props.app.component) return
  loading.value = true
  failed.value = ''
  try {
    const module = await props.app.component()
    if (!disposed) {
      component.value = (module as { default?: Component }).default ?? (module as unknown as Component)
    }
  } catch (error) {
    if (!disposed) failed.value = error instanceof Error ? error.message : String(error)
  } finally {
    if (!disposed) loading.value = false
  }
}

watch(
  () => props.app.id,
  () => {
    component.value = null
    void load()
  },
)

onMounted(load)
onBeforeUnmount(() => {
  disposed = true
})
</script>

<template>
  <div class="app-host">
    <ComingSoonApp v-if="app.comingSoon" :app="app" />
    <div v-else-if="loading" class="app-host__state">
      <span class="app-host__spinner" />
      <p>{{ t('desktop.loadingApp') }}</p>
    </div>
    <div v-else-if="failed" class="app-host__state app-host__state--error">
      <Icon name="alert" :size="30" />
      <p>{{ failed }}</p>
      <button class="button button--sm" @click="load">{{ t('desktop.retry') }}</button>
    </div>
    <div
      v-else-if="component"
      class="app-host__view"
      :class="{ 'app-host__view--bare': app.bare }"
    >
      <component :is="component" />
    </div>
  </div>
</template>

<style scoped>
.app-host {
  height: 100%;
  min-height: 0;
  overflow: hidden;
  background: var(--panel-soft);
}

.app-host__view {
  height: 100%;
  min-height: 0;
  overflow: auto;
  padding: 18px 20px 24px;
}

.app-host__view--bare {
  padding: 0;
  overflow: hidden;
}

.app-host__state {
  height: 100%;
  min-height: 220px;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  color: var(--muted);
  font-size: 12px;
}

.app-host__state--error {
  color: var(--danger);
}

.app-host__state p {
  margin: 0;
  max-width: 460px;
  text-align: center;
  line-height: 1.6;
}

.app-host__spinner {
  width: 22px;
  height: 22px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: app-host-spin 0.8s linear infinite;
}

@keyframes app-host-spin {
  to {
    transform: rotate(360deg);
  }
}

@media (max-width: 767px) {
  .app-host__view {
    padding: 12px 12px 18px;
  }

  .app-host__view--bare {
    padding: 0;
  }
}
</style>
