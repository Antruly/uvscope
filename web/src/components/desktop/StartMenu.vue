<script setup lang="ts">
import { computed, nextTick, onMounted, ref } from 'vue'
import { useRouter } from 'vue-router'
import AppTile from './AppTile.vue'
import Icon from '../Icon.vue'
import { useAuthStore } from '../../stores/auth'
import { useDesktopStore } from '../../stores/desktop'
import { useI18nStore } from '../../stores/i18n'
import { useUiStore } from '../../stores/ui'
import { canOpenApp, DESKTOP_APPS, type DesktopApp, type DesktopAppCategory } from '../../apps/registry'

const auth = useAuthStore()
const desktop = useDesktopStore()
const i18n = useI18nStore()
const ui = useUiStore()
const router = useRouter()
const t = i18n.t

const query = ref('')
const searchRef = ref<HTMLInputElement | null>(null)

const visibleApps = computed(() =>
  DESKTOP_APPS.filter((app) =>
    canOpenApp(app, {
      user: auth.user ? { role: auth.user.role } : null,
      moduleEnabled: auth.moduleEnabled,
      canAdminUsers: auth.canAdminUsers,
      canAdminSettings: auth.canAdminSettings,
      can: auth.can,
    }),
  ),
)

const filtered = computed(() => {
  const text = query.value.trim().toLowerCase()
  if (!text) return visibleApps.value
  return visibleApps.value.filter((app) => t(app.titleKey).toLowerCase().includes(text))
})

const categories: DesktopAppCategory[] = ['desktop', 'workspace', 'gateway', 'system']

const groups = computed(() =>
  categories
    .map((category) => ({
      category,
      apps: filtered.value.filter((app) => app.category === category),
    }))
    .filter((group) => group.apps.length > 0),
)

const initials = computed(() => (auth.user?.username || 'u').slice(0, 1).toUpperCase())

function open(app: DesktopApp) {
  desktop.openApp(app)
}

function close() {
  desktop.startMenuOpen = false
}

async function logout() {
  close()
  await auth.logout()
  void router.push('/')
}

onMounted(() => {
  if (!desktop.isMobile) {
    void nextTick(() => searchRef.value?.focus())
  }
})
</script>

<template>
  <div class="menu-scrim" @pointerdown.self="close">
    <section class="start" :class="{ 'start--mobile': desktop.isMobile }" @pointerdown.stop>
      <header class="start__head">
        <span class="start__mark"><Icon name="grid" :size="18" /></span>
        <div class="start__title">
          <strong>{{ t('desktop.start') }}</strong>
          <small>{{ t('desktop.menu.subtitle') }}</small>
        </div>
        <label class="start__search">
          <Icon name="search" :size="14" />
          <input
            ref="searchRef"
            v-model="query"
            type="search"
            :placeholder="t('desktop.menu.search')"
            :aria-label="t('desktop.menu.search')"
          />
        </label>
      </header>

      <div class="start__body">
        <section v-for="group in groups" :key="group.category" class="start__group">
          <h3>{{ t(`desktop.menu.category.${group.category}`) }}</h3>
          <div class="start__grid">
            <AppTile
              v-for="app in group.apps"
              :key="app.id"
              :app="app"
              @open="open"
            />
          </div>
        </section>
        <p v-if="!filtered.length" class="start__empty">{{ t('desktop.menu.empty') }}</p>
      </div>

      <footer class="start__user">
        <span class="start__avatar">{{ initials }}</span>
        <div class="start__user-copy">
          <strong>{{ auth.user?.username }}</strong>
          <small>{{ auth.user?.roleDescription || auth.user?.role }}</small>
        </div>
        <button class="start__icon" type="button" :title="t('language.switch')" @click="i18n.toggleLocale">
          {{ i18n.nextLabel }}
        </button>
        <button class="start__icon" type="button" :title="ui.themeTitle" @click="ui.cycleTheme">
          <Icon :name="ui.themeIcon" :size="15" />
        </button>
        <button class="start__logout" type="button" @click="logout">
          <Icon name="logout" :size="15" />
          <span>{{ t('shell.signOut') }}</span>
        </button>
      </footer>
    </section>
  </div>
</template>

<style scoped>
.menu-scrim {
  position: absolute;
  inset: 0;
  z-index: 8900;
  background: rgba(2, 5, 9, 0.28);
}

.start {
  position: absolute;
  left: 12px;
  bottom: calc(var(--desktop-taskbar-h, 58px) + 10px);
  display: flex;
  flex-direction: column;
  width: min(520px, calc(100vw - 24px));
  max-height: min(640px, calc(100vh - var(--desktop-taskbar-h, 58px) - 40px));
  overflow: hidden;
  border: 1px solid var(--border-strong);
  border-radius: 16px;
  background: rgba(12, 18, 27, 0.94);
  backdrop-filter: blur(26px) saturate(1.3);
  -webkit-backdrop-filter: blur(26px) saturate(1.3);
  box-shadow: 0 30px 80px rgba(0, 0, 0, 0.55);
  color: var(--text);
  animation: start-in 0.16s ease both;
}

.start__head {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 14px 14px 11px;
  border-bottom: 1px solid var(--border);
}

.start__mark {
  display: grid;
  place-items: center;
  width: 34px;
  height: 34px;
  border-radius: 10px;
  color: var(--accent);
  background: rgba(var(--accent-rgb), 0.12);
  border: 1px solid rgba(var(--accent-rgb), 0.28);
}

.start__title {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
}

.start__title strong {
  font-size: 13px;
  font-weight: 650;
}

.start__title small {
  color: var(--faint);
  font-size: 10px;
}

.start__search {
  display: flex;
  align-items: center;
  gap: 6px;
  margin-left: auto;
  padding: 0 9px;
  height: 32px;
  border: 1px solid var(--border);
  border-radius: 9px;
  background: var(--panel-soft);
  color: var(--faint);
}

.start__search input {
  width: 130px;
  border: 0;
  outline: 0;
  background: transparent;
  color: var(--text);
  font-size: 12px;
}

.start__search input::placeholder {
  color: var(--faint);
}

.start__body {
  flex: 1;
  min-height: 0;
  overflow-y: auto;
  padding: 10px 12px 14px;
}

.start__group + .start__group {
  margin-top: 6px;
}

.start__group h3 {
  margin: 10px 4px 4px;
  color: var(--faint);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.11em;
  text-transform: uppercase;
}

.start__grid {
  display: grid;
  grid-template-columns: repeat(5, minmax(0, 1fr));
  gap: 2px;
}

.start__empty {
  margin: 30px 0;
  text-align: center;
  color: var(--faint);
  font-size: 12px;
}

.start__user {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 10px 14px;
  border-top: 1px solid var(--border);
  background: rgba(8, 12, 19, 0.5);
}

.start__avatar {
  display: grid;
  place-items: center;
  width: 32px;
  height: 32px;
  border-radius: 50%;
  background: rgba(var(--accent-rgb), 0.16);
  color: var(--accent);
  font-size: 12px;
  font-weight: 700;
}

.start__user-copy {
  display: flex;
  flex-direction: column;
  gap: 1px;
  min-width: 0;
  flex: 1;
}

.start__user-copy strong {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  font-size: 12px;
  font-weight: 620;
}

.start__user-copy small {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--faint);
  font-size: 10px;
}

.start__logout {
  display: inline-flex;
  align-items: center;
  gap: 6px;
  margin-left: 8px;
  height: 30px;
  padding: 0 10px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: transparent;
  color: var(--muted);
  font-size: 11px;
  cursor: pointer;
}

.start__icon {
  display: grid;
  place-items: center;
  min-width: 30px;
  height: 30px;
  padding: 0 7px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: transparent;
  color: var(--muted);
  font-size: 10.5px;
  font-weight: 650;
  cursor: pointer;
}

.start__icon:hover {
  background: var(--panel-hover);
  color: var(--text);
}

.start__logout:hover {
  border-color: rgba(var(--danger-rgb), 0.35);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
}

@keyframes start-in {
  from {
    opacity: 0;
    transform: translateY(6px) scale(0.99);
  }
  to {
    opacity: 1;
    transform: translateY(0) scale(1);
  }
}

@media (max-width: 767px) {
  .start {
    inset: 0 0 var(--desktop-taskbar-h, 58px) 0;
    width: auto;
    max-height: none;
    border-radius: 0;
    border-left: 0;
    border-right: 0;
  }

  .start__head {
    padding: calc(12px + env(safe-area-inset-top, 0px)) 14px 10px;
  }

  .start__search {
    display: none;
  }

  .start__grid {
    grid-template-columns: repeat(3, minmax(0, 1fr));
    gap: 4px;
  }

  .start__user {
    padding-bottom: calc(10px + env(safe-area-inset-bottom, 0px));
  }
}
</style>
