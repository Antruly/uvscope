import type { Component } from 'vue'
import type { ModuleMap } from '../types'

export type DesktopAppCategory = 'desktop' | 'workspace' | 'gateway' | 'system'
export type DesktopRole = 'admin' | 'operator' | 'viewer'

export interface DesktopApp {
  id: string
  titleKey: string
  icon: string
  category: DesktopAppCategory
  module?: keyof ModuleMap
  admin?: 'users' | 'settings'
  roles?: DesktopRole[]
  capability?: string
  component?: () => Promise<{ default: Component }>
  defaultSize: { w: number; h: number }
  accent: string
  comingSoon?: boolean
  singleInstance?: boolean
  pinned?: boolean
  bare?: boolean
}

export interface DesktopAuth {
  user: { role: DesktopRole } | null
  moduleEnabled: (module: keyof ModuleMap) => boolean
  canAdminUsers: boolean
  canAdminSettings: boolean
  can: (permission: string) => boolean
}

export const DESKTOP_APPS: DesktopApp[] = [
  {
    id: 'terminal',
    titleKey: 'nav.terminal',
    icon: 'terminal',
    category: 'workspace',
    module: 'terminal',
    capability: 'terminal.use',
    component: () => import('../apps/TerminalApp.vue'),
    defaultSize: { w: 920, h: 580 },
    accent: '#4be3c2',
    pinned: true,
    bare: true,
  },
  {
    id: 'http',
    titleKey: 'nav.http',
    icon: 'bolt',
    roles: ['admin', 'operator'],
    category: 'workspace',
    module: 'http',
    component: () => import('../views/HttpView.vue'),
    defaultSize: { w: 1120, h: 760 },
    accent: '#4be3c2',
    pinned: true,
  },
  {
    id: 'websocket',
    titleKey: 'nav.websocket',
    icon: 'pulse',
    roles: ['admin', 'operator'],
    category: 'workspace',
    module: 'websocket',
    component: () => import('../views/WebSocketView.vue'),
    defaultSize: { w: 1040, h: 720 },
    accent: '#7c9cff',
  },
  {
    id: 'transport',
    titleKey: 'nav.transport',
    icon: 'layers',
    roles: ['admin', 'operator'],
    category: 'workspace',
    module: 'tcpudp',
    component: () => import('../views/TransportView.vue'),
    defaultSize: { w: 1040, h: 720 },
    accent: '#f0b35c',
  },
  {
    id: 'listeners',
    titleKey: 'nav.listeners',
    icon: 'server',
    roles: ['admin', 'operator'],
    category: 'gateway',
    module: 'tcpudp',
    component: () => import('../views/ListenersView.vue'),
    defaultSize: { w: 1040, h: 720 },
    accent: '#62e6a7',
  },
  {
    id: 'socks5',
    titleKey: 'nav.socks5',
    icon: 'key',
    roles: ['admin', 'operator'],
    category: 'gateway',
    module: 'tcpudp',
    component: () => import('../views/Socks5View.vue'),
    defaultSize: { w: 1000, h: 700 },
    accent: '#d18aff',
  },
  {
    id: 'soap',
    titleKey: 'nav.soap',
    icon: 'braces',
    roles: ['admin', 'operator'],
    category: 'workspace',
    module: 'soap',
    component: () => import('../views/SoapView.vue'),
    defaultSize: { w: 1040, h: 740 },
    accent: '#7c9cff',
  },
  {
    id: 'tls',
    titleKey: 'nav.tls',
    icon: 'shield',
    roles: ['admin', 'operator'],
    category: 'workspace',
    module: 'tls',
    component: () => import('../views/TlsView.vue'),
    defaultSize: { w: 1040, h: 720 },
    accent: '#62e6a7',
  },
  {
    id: 'proxy',
    titleKey: 'nav.proxy',
    icon: 'route',
    roles: ['admin', 'operator'],
    category: 'gateway',
    module: 'proxy',
    component: () => import('../views/ProxyView.vue'),
    defaultSize: { w: 1140, h: 780 },
    accent: '#4be3c2',
    pinned: true,
  },
  {
    id: 'commands',
    titleKey: 'nav.commands',
    icon: 'search',
    category: 'workspace',
    module: 'terminal',
    roles: ['admin', 'operator'],
    component: () => import('../views/CommandLibraryView.vue'),
    defaultSize: { w: 1000, h: 700 },
    accent: '#8a9bb1',
  },
  {
    id: 'users',
    titleKey: 'nav.users',
    icon: 'users',
    category: 'system',
    admin: 'users',
    component: () => import('../views/UsersView.vue'),
    defaultSize: { w: 1020, h: 720 },
    accent: '#f0b35c',
    singleInstance: true,
  },
  {
    id: 'settings',
    titleKey: 'nav.settings',
    icon: 'settings',
    category: 'system',
    admin: 'settings',
    component: () => import('../views/SettingsView.vue'),
    defaultSize: { w: 1020, h: 740 },
    accent: '#8a9bb1',
    singleInstance: true,
    pinned: true,
  },
  {
    id: 'files',
    titleKey: 'app.files',
    icon: 'folder',
    category: 'desktop',
    capability: 'files.read',
    component: () => import('../apps/FilesApp.vue'),
    defaultSize: { w: 1040, h: 720 },
    accent: '#7c9cff',
    singleInstance: true,
    pinned: true,
    bare: true,
  },
  {
    id: 'tasks',
    titleKey: 'app.tasks',
    icon: 'cpu',
    category: 'desktop',
    capability: 'process.read',
    component: () => import('../apps/TasksApp.vue'),
    defaultSize: { w: 1080, h: 720 },
    accent: '#f0b35c',
    singleInstance: true,
    pinned: true,
    bare: true,
  },
  {
    id: 'browser',
    titleKey: 'app.browser',
    icon: 'globe',
    category: 'desktop',
    capability: 'browser.use',
    component: () => import('../apps/BrowserApp.vue'),
    defaultSize: { w: 1120, h: 780 },
    accent: '#62e6a7',
    singleInstance: true,
    pinned: true,
    bare: true,
  },
  {
    id: 'vscode',
    titleKey: 'app.vscode',
    icon: 'code',
    category: 'desktop',
    capability: 'vscode.use',
    component: () => import('../apps/VSCodeApp.vue'),
    defaultSize: { w: 1140, h: 780 },
    accent: '#a3b8ff',
    singleInstance: true,
    bare: true,
  },
  {
    id: 'about',
    titleKey: 'nav.about',
    icon: 'spark',
    category: 'system',
    component: () => import('../views/AboutView.vue'),
    defaultSize: { w: 760, h: 600 },
    accent: '#4be3c2',
    singleInstance: true,
  },
  {
    id: 'help',
    titleKey: 'nav.help',
    icon: 'help',
    category: 'system',
    component: () => import('../views/HelpView.vue'),
    defaultSize: { w: 860, h: 660 },
    accent: '#8a9bb1',
    singleInstance: true,
  },
]

export function findDesktopApp(id: string): DesktopApp | undefined {
  return DESKTOP_APPS.find((item) => item.id === id)
}

export function canOpenApp(app: DesktopApp, auth: DesktopAuth): boolean {
  if (!auth.user) return false
  if (app.capability && !auth.can(app.capability)) return false
  if (app.roles && !app.roles.includes(auth.user.role)) return false
  if (app.module && !auth.moduleEnabled(app.module)) return false
  if (app.admin === 'users' && !auth.canAdminUsers) return false
  if (app.admin === 'settings' && !auth.canAdminSettings) return false
  return true
}
