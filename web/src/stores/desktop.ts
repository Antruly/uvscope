import { computed, ref, watch, type CSSProperties } from 'vue'
import { defineStore } from 'pinia'
import type { DesktopApp } from '../apps/registry'

export interface DesktopWindow {
  id: string
  appId: string
  titleKey: string
  icon: string
  x: number
  y: number
  w: number
  h: number
  z: number
  minimized: boolean
  maximized: boolean
}

export interface WallpaperPreset {
  id: string
  nameKey: string
  kind: 'gradient' | 'color'
  value: string
}

export interface DesktopPrefs {
  wallpaperId: string
  customImage: string
  fit: 'cover' | 'contain'
  dim: number
  blur: number
}

export const WALLPAPERS: WallpaperPreset[] = [
  {
    id: 'aurora',
    nameKey: 'desktop.wallpaper.aurora',
    kind: 'gradient',
    value:
      'radial-gradient(1200px 700px at 18% 12%, rgba(75,227,194,0.22), transparent 60%), radial-gradient(900px 600px at 82% 18%, rgba(124,156,255,0.2), transparent 62%), linear-gradient(140deg, #060a12 0%, #0b1420 46%, #081a1f 100%)',
  },
  {
    id: 'nebula',
    nameKey: 'desktop.wallpaper.nebula',
    kind: 'gradient',
    value:
      'radial-gradient(900px 620px at 78% 12%, rgba(209,138,255,0.2), transparent 60%), radial-gradient(800px 700px at 12% 78%, rgba(75,227,194,0.14), transparent 64%), linear-gradient(145deg, #080611 0%, #130f22 52%, #0a1020 100%)',
  },
  {
    id: 'sunset',
    nameKey: 'desktop.wallpaper.sunset',
    kind: 'gradient',
    value:
      'radial-gradient(900px 600px at 20% 85%, rgba(255,107,129,0.2), transparent 60%), radial-gradient(800px 500px at 80% 15%, rgba(240,179,92,0.18), transparent 62%), linear-gradient(150deg, #0d0a12 0%, #1d1220 50%, #141019 100%)',
  },
  {
    id: 'graphite',
    nameKey: 'desktop.wallpaper.graphite',
    kind: 'color',
    value: '#0a0e15',
  },
  {
    id: 'deep',
    nameKey: 'desktop.wallpaper.deep',
    kind: 'gradient',
    value:
      'radial-gradient(1100px 700px at 50% -10%, rgba(124,156,255,0.14), transparent 62%), linear-gradient(180deg, #07111d 0%, #050a12 100%)',
  },
  {
    id: 'mint',
    nameKey: 'desktop.wallpaper.mint',
    kind: 'gradient',
    value:
      'radial-gradient(900px 700px at 70% 80%, rgba(75,227,194,0.2), transparent 62%), linear-gradient(140deg, #05100f 0%, #071c1b 55%, #04100f 100%)',
  },
]

export const DESKTOP_TASKBAR_H = 58
const STORAGE_KEY = 'uvscope-desktop-prefs'

const defaultPrefs: DesktopPrefs = {
  wallpaperId: 'aurora',
  customImage: '',
  fit: 'cover',
  dim: 16,
  blur: 0,
}

function loadPrefs(): DesktopPrefs {
  try {
    const raw = localStorage.getItem(STORAGE_KEY)
    if (!raw) return { ...defaultPrefs }
    const parsed = JSON.parse(raw) as Partial<DesktopPrefs>
    return {
      wallpaperId: typeof parsed.wallpaperId === 'string' ? parsed.wallpaperId : defaultPrefs.wallpaperId,
      customImage: typeof parsed.customImage === 'string' ? parsed.customImage : '',
      fit: parsed.fit === 'contain' ? 'contain' : 'cover',
      dim: typeof parsed.dim === 'number' ? Math.min(80, Math.max(0, parsed.dim)) : defaultPrefs.dim,
      blur: typeof parsed.blur === 'number' ? Math.min(24, Math.max(0, parsed.blur)) : defaultPrefs.blur,
    }
  } catch {
    return { ...defaultPrefs }
  }
}

function savePrefs(prefs: DesktopPrefs) {
  try {
    localStorage.setItem(STORAGE_KEY, JSON.stringify(prefs))
  } catch {
    // Wallpaper preferences are a convenience; private-mode storage failures must not break the shell.
  }
}

function detectMobile(): boolean {
  if (typeof window === 'undefined' || !window.matchMedia) return false
  return window.matchMedia('(max-width: 767px)').matches
}

export const useDesktopStore = defineStore('desktop', () => {
  const prefs = ref<DesktopPrefs>(loadPrefs())
  const windows = ref<DesktopWindow[]>([])
  const activeId = ref('')
  const startMenuOpen = ref(false)
  const wallpaperOpen = ref(false)
  const isMobile = ref(detectMobile())

  let zCounter = 10
  let windowSeq = 0
  const layoutUser = ref<string | number>('')
  let layoutTimer: number | undefined
  const LAYOUT_PREFIX = 'uvscope-desktop-windows:'

  const activeWindow = computed(
    () => windows.value.find((item) => item.id === activeId.value) || null,
  )
  const wallpaper = computed(
    () => WALLPAPERS.find((item) => item.id === prefs.value.wallpaperId) || WALLPAPERS[0],
  )
  const wallpaperStyle = computed<CSSProperties>(() => {
    if (prefs.value.customImage) {
      return {
        backgroundImage: `url("${prefs.value.customImage}")`,
        backgroundSize: prefs.value.fit,
        backgroundPosition: 'center',
        backgroundRepeat: 'no-repeat',
      }
    }
    if (wallpaper.value.kind === 'gradient') {
      return { backgroundImage: wallpaper.value.value }
    }
    return { backgroundColor: wallpaper.value.value }
  })

  watch(
    prefs,
    (value) => {
      savePrefs(value)
    },
    { deep: true },
  )

  if (typeof window !== 'undefined' && window.matchMedia) {
    const query = window.matchMedia('(max-width: 767px)')
    const update = () => {
      isMobile.value = query.matches
    }
    if (query.addEventListener) query.addEventListener('change', update)
    else query.addListener(update)
  }

  function setWallpaper(id: string) {
    prefs.value.wallpaperId = id
    prefs.value.customImage = ''
  }

  function setCustomWallpaper(dataUrl: string) {
    prefs.value.customImage = dataUrl
  }

  function resetWallpaper() {
    prefs.value = { ...prefs.value, wallpaperId: defaultPrefs.wallpaperId, customImage: '' }
  }

  function nextRect(app: DesktopApp): Pick<DesktopWindow, 'x' | 'y' | 'w' | 'h'> {
    const vw = window.innerWidth || 1280
    const vh = window.innerHeight || 800
    const w = Math.max(380, Math.min(app.defaultSize.w, vw - 48))
    const h = Math.max(260, Math.min(app.defaultSize.h, vh - DESKTOP_TASKBAR_H - 48))
    const offset = windows.value.length % 7
    const x = Math.min(
      Math.max(12, Math.round((vw - w) / 2) + (offset - 3) * 26),
      Math.max(12, vw - w - 12),
    )
    const y = Math.min(
      Math.max(12, Math.round((vh - DESKTOP_TASKBAR_H - h) / 2) + (offset - 3) * 22),
      Math.max(12, vh - DESKTOP_TASKBAR_H - h - 12),
    )
    return { x, y, w, h }
  }

  function openApp(app: DesktopApp) {
    startMenuOpen.value = false
    if (app.singleInstance) {
      const existing = windows.value.find((item) => item.appId === app.id)
      if (existing) {
        focusWindow(existing.id)
        return
      }
    }
    const mobile = isMobile.value
    const rect = mobile ? { x: 0, y: 0, w: 0, h: 0 } : nextRect(app)
    const win: DesktopWindow = {
      id: `win-${++windowSeq}`,
      appId: app.id,
      titleKey: app.titleKey,
      icon: app.icon,
      ...rect,
      z: ++zCounter,
      minimized: false,
      maximized: mobile,
    }
    windows.value = [...windows.value, win]
    activeId.value = win.id
  }

  function focusWindow(id: string) {
    const win = windows.value.find((item) => item.id === id)
    if (!win) return
    win.minimized = false
    win.z = ++zCounter
    activeId.value = id
  }

  function minimizeWindow(id: string) {
    const win = windows.value.find((item) => item.id === id)
    if (!win) return
    win.minimized = true
    if (activeId.value === id) {
      const next = windows.value
        .filter((item) => !item.minimized)
        .sort((a, b) => b.z - a.z)[0]
      activeId.value = next?.id ?? ''
    }
  }

  function toggleMaximize(id: string) {
    const win = windows.value.find((item) => item.id === id)
    if (!win) return
    win.maximized = !win.maximized
    focusWindow(id)
  }

  function closeWindow(id: string) {
    windows.value = windows.value.filter((item) => item.id !== id)
    if (activeId.value === id) {
      const next = windows.value
        .filter((item) => !item.minimized)
        .sort((a, b) => b.z - a.z)[0]
      activeId.value = next?.id ?? ''
    }
  }

  function moveWindow(id: string, x: number, y: number) {
    const win = windows.value.find((item) => item.id === id)
    if (!win) return
    const vw = window.innerWidth || 1280
    const vh = window.innerHeight || 800
    win.x = Math.min(Math.max(0, x), Math.max(0, vw - win.w))
    win.y = Math.min(Math.max(0, y), Math.max(0, vh - DESKTOP_TASKBAR_H - 32))
  }

  function resizeWindow(id: string, w: number, h: number) {
    const win = windows.value.find((item) => item.id === id)
    if (!win) return
    const vw = window.innerWidth || 1280
    const vh = window.innerHeight || 800
    win.w = Math.min(Math.max(360, w), Math.max(360, vw - win.x))
    win.h = Math.min(Math.max(220, h), Math.max(220, vh - DESKTOP_TASKBAR_H - win.y))
  }

  function clampAll() {
    const vw = window.innerWidth || 1280
    const vh = window.innerHeight || 800
    for (const win of windows.value) {
      win.w = Math.min(Math.max(360, win.w), Math.max(360, vw - 16))
      win.h = Math.min(Math.max(220, win.h), Math.max(220, vh - DESKTOP_TASKBAR_H - 16))
      win.x = Math.min(Math.max(0, win.x), Math.max(0, vw - win.w))
      win.y = Math.min(Math.max(0, win.y), Math.max(0, vh - DESKTOP_TASKBAR_H - win.h))
    }
  }

  function saveLayout() {
    if (layoutUser.value === '') return
    try {
      const activeIndex = windows.value.findIndex((item) => item.id === activeId.value)
      localStorage.setItem(
        `${LAYOUT_PREFIX}${layoutUser.value}`,
        JSON.stringify({
          windows: windows.value.map((item) => ({
            appId: item.appId,
            titleKey: item.titleKey,
            icon: item.icon,
            x: item.x,
            y: item.y,
            w: item.w,
            h: item.h,
            z: item.z,
            minimized: item.minimized,
            maximized: item.maximized,
          })),
          activeIndex,
        }),
      )
    } catch {
      // Layout persistence is a convenience.
    }
  }

  function hydrateLayout(userId: string | number, allowedAppIds: string[]) {
    if (layoutUser.value === userId && windows.value.length > 0) return
    if (layoutUser.value !== userId) {
      windows.value = []
      activeId.value = ''
      zCounter = 10
      windowSeq = 0
    }
    layoutUser.value = userId
    try {
      const raw = localStorage.getItem(`${LAYOUT_PREFIX}${userId}`)
      if (!raw) return
      const data = JSON.parse(raw) as {
        windows?: Array<Record<string, unknown>>
        activeIndex?: unknown
      }
      if (!Array.isArray(data.windows)) return
      const restored: DesktopWindow[] = []
      let index = 0
      for (const item of data.windows) {
        if (!item || typeof item.appId !== 'string' || !allowedAppIds.includes(item.appId)) continue
        index += 1
        const z = Number.isFinite(Number(item.z)) ? Number(item.z) : ++zCounter
        zCounter = Math.max(zCounter, z)
        restored.push({
          id: `restored-${index}`,
          appId: item.appId,
          titleKey: typeof item.titleKey === 'string' ? item.titleKey : item.appId,
          icon: typeof item.icon === 'string' ? item.icon : 'dot',
          x: Number(item.x) || 0,
          y: Number(item.y) || 0,
          w: Number(item.w) || 720,
          h: Number(item.h) || 480,
          z,
          minimized: Boolean(item.minimized),
          maximized: Boolean(item.maximized),
        })
      }
      if (!restored.length) return
      windows.value = restored
      windowSeq = Math.max(windowSeq, restored.length)
      const activeIndex = Number.isInteger(data.activeIndex) ? Number(data.activeIndex) : -1
      activeId.value =
        restored[activeIndex]?.id ||
        restored.find((item) => !item.minimized)?.id ||
        ''
    } catch {
      // A malformed layout must not break the desktop.
    }
  }

  watch(
    [windows, activeId],
    () => {
      if (layoutUser.value === '') return
      window.clearTimeout(layoutTimer)
      layoutTimer = window.setTimeout(saveLayout, 300)
    },
    { deep: true },
  )

  function goHome() {
    activeId.value = ''
    startMenuOpen.value = false
    wallpaperOpen.value = false
  }

  function closeAll() {
    windows.value = []
    activeId.value = ''
    startMenuOpen.value = false
    wallpaperOpen.value = false
  }

  return {
    prefs,
    windows,
    activeId,
    activeWindow,
    startMenuOpen,
    wallpaperOpen,
    isMobile,
    wallpaper,
    wallpaperStyle,
    setWallpaper,
    setCustomWallpaper,
    resetWallpaper,
    openApp,
    focusWindow,
    minimizeWindow,
    toggleMaximize,
    closeWindow,
    moveWindow,
    resizeWindow,
    clampAll,
    hydrateLayout,
    goHome,
    closeAll,
  }
})
