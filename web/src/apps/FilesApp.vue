<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import Icon from '../components/Icon.vue'
import { api, ApiError, errorMessage, get, post, put } from '../api'
import { useAuthStore } from '../stores/auth'
import { useI18nStore } from '../stores/i18n'
import { useUiStore } from '../stores/ui'

defineOptions({ name: 'FilesApp' })

interface RootEntry {
  path: string
  name: string
  exists: boolean
}

interface FileEntry {
  name: string
  path: string
  type: 'file' | 'dir' | 'symlink' | 'other'
  size: number
  modifiedAt: string
  hidden: boolean
  target?: string
}

interface ReadResult {
  path: string
  name: string
  size: number
  modifiedAt: string
  encoding: 'text' | 'base64'
  binary: boolean
  content: string
  hash: string
}

interface TrashEntry {
  id: string
  originalPath: string
  name: string
  size: number
  deletedAt: string
}

interface EditorState {
  path: string
  name: string
  content: string
  encoding: 'text' | 'base64'
  binary: boolean
  hash: string
  size: number
  modifiedAt: string
}

const auth = useAuthStore()
const i18n = useI18nStore()
const ui = useUiStore()
const t = i18n.t

const roots = ref<RootEntry[]>([])
const unrestricted = ref(false)
const rootPath = ref('')
const currentPath = ref('')
const parentPath = ref('')
const entries = ref<FileEntry[]>([])
const truncated = ref(false)
const loading = ref(true)
const initialized = ref(false)
const errorText = ref('')
const view = ref<'files' | 'trash'>('files')
const trashEntries = ref<TrashEntry[]>([])
const uploading = ref(false)
const uploadLabel = ref('')
const fileInput = ref<HTMLInputElement | null>(null)

const editor = ref<EditorState | null>(null)
const editorOriginal = ref('')
const saving = ref(false)
const editorError = ref('')

const dialog = ref<{ mode: 'mkdir' | 'rename'; entry?: FileEntry } | null>(null)
const dialogValue = ref('')
const dialogBusy = ref(false)

const canWrite = computed(() => auth.canWriteFiles)
const canDelete = computed(() => auth.canDeleteFiles)
const noRoots = computed(() => initialized.value && roots.value.length === 0)
const canGoUp = computed(
  () =>
    Boolean(parentPath.value) &&
    parentPath.value !== currentPath.value &&
    currentPath.value !== rootPath.value,
)
const editorDirty = computed(
  () =>
    Boolean(editor.value && !editor.value.binary) &&
    editor.value?.content !== editorOriginal.value,
)
const imagePreview = computed(() => {
  const value = editor.value
  if (!value || !value.binary || !isImage(value.name)) return ''
  return `data:${imageMime(value.name)};base64,${value.content}`
})

function joinPath(directory: string, name: string) {
  const separator = directory.includes('\\') && !directory.includes('/') ? '\\' : '/'
  const base = directory.replace(/[\\/]+$/, '')
  return base ? `${base}${separator}${name}` : `${separator}${name}`
}

function formatSize(size: number) {
  if (!size) return '0 B'
  const units = ['B', 'KB', 'MB', 'GB', 'TB']
  let value = size
  let unit = 0
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024
    unit += 1
  }
  return `${value >= 10 || unit === 0 ? Math.round(value) : value.toFixed(1)} ${units[unit]}`
}

function formatDate(value: string) {
  if (!value) return ''
  const date = new Date(value)
  if (Number.isNaN(date.getTime())) return value
  return date.toLocaleString(i18n.locale, {
    month: 'short',
    day: 'numeric',
    hour: '2-digit',
    minute: '2-digit',
  })
}

function extension(name: string) {
  const index = name.lastIndexOf('.')
  return index >= 0 ? name.slice(index + 1).toLowerCase() : ''
}

const imageExtensions = ['png', 'jpg', 'jpeg', 'gif', 'webp', 'svg', 'bmp', 'ico', 'avif']
const codeExtensions = [
  'js', 'ts', 'jsx', 'tsx', 'vue', 'json', 'css', 'scss', 'html', 'md', 'py', 'c',
  'h', 'cc', 'cpp', 'hpp', 'go', 'rs', 'java', 'sh', 'bash', 'yml', 'yaml', 'toml',
  'xml', 'sql', 'ini', 'conf', 'log',
]

function isImage(name: string) {
  return imageExtensions.includes(extension(name))
}

function imageMime(name: string) {
  const ext = extension(name)
  if (ext === 'svg') return 'image/svg+xml'
  if (ext === 'ico') return 'image/x-icon'
  if (ext === 'jpg' || ext === 'jpeg') return 'image/jpeg'
  return `image/${ext || 'png'}`
}

function entryIcon(entry: FileEntry) {
  if (entry.type === 'dir') return 'folder'
  if (entry.type === 'symlink') return 'external'
  if (isImage(entry.name)) return 'image'
  if (codeExtensions.includes(extension(entry.name))) return 'code'
  return 'file-text'
}

async function loadRoots() {
  try {
    const response = await get<{ ok: boolean; unrestricted: boolean; roots: RootEntry[] }>(
      '/api/files/roots',
    )
    roots.value = response.roots || []
    unrestricted.value = response.unrestricted
    initialized.value = true
    if (roots.value.length) {
      rootPath.value = roots.value[0].path
      await navigate(rootPath.value)
    } else {
      loading.value = false
    }
  } catch (error) {
    initialized.value = true
    errorText.value = errorMessage(error)
    loading.value = false
  }
}

async function navigate(path: string) {
  if (!path) return
  loading.value = true
  errorText.value = ''
  try {
    const response = await get<{
      ok: boolean
      path: string
      parent: string
      entries: FileEntry[]
      truncated: boolean
    }>(`/api/files/list?path=${encodeURIComponent(path)}`)
    currentPath.value = response.path
    parentPath.value = response.parent
    entries.value = response.entries || []
    truncated.value = response.truncated
    view.value = 'files'
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    loading.value = false
  }
}

async function refresh() {
  if (view.value === 'trash') await loadTrash()
  else await navigate(currentPath.value)
}

function goUp() {
  if (canGoUp.value) void navigate(parentPath.value)
}

function changeRoot() {
  if (rootPath.value) void navigate(rootPath.value)
}

async function open(entry: FileEntry) {
  if (entry.type === 'dir') {
    rootPath.value = rootPath.value || currentPath.value
    await navigate(entry.path)
    return
  }
  if (entry.type === 'symlink') {
    const before = currentPath.value
    await navigate(entry.path)
    if (errorText.value || currentPath.value === before) {
      errorText.value = ''
      await openFile(entry)
    }
    return
  }
  await openFile(entry)
}

async function openFile(entry: FileEntry) {
  errorText.value = ''
  try {
    const response = await get<ReadResult & { ok: boolean }>(
      `/api/files/read?path=${encodeURIComponent(entry.path)}&max=2097152`,
    )
    editor.value = {
      path: response.path,
      name: response.name,
      content: response.content,
      encoding: response.encoding,
      binary: response.binary,
      hash: response.hash,
      size: response.size,
      modifiedAt: response.modifiedAt,
    }
    editorOriginal.value = response.encoding === 'text' ? response.content : ''
    editorError.value = ''
  } catch (error) {
    ui.toastError(error, t('files.openFailed'))
  }
}

async function saveEditor() {
  const value = editor.value
  if (!value || value.binary || saving.value) return
  saving.value = true
  editorError.value = ''
  try {
    const response = await put<{
      ok: boolean
      path: string
      size: number
      modifiedAt: string
      hash: string
    }>('/api/files/write', {
      path: value.path,
      content: value.content,
      encoding: 'text',
      expectedHash: value.hash,
    })
    value.hash = response.hash
    value.size = response.size
    value.modifiedAt = response.modifiedAt
    editorOriginal.value = value.content
    ui.notify('success', t('files.saved'), value.name)
    await refresh()
  } catch (error) {
    if (error instanceof ApiError && error.code === 'conflict') {
      editorError.value = t('files.editor.conflict')
    } else {
      editorError.value = errorMessage(error)
    }
  } finally {
    saving.value = false
  }
}

async function reloadEditor() {
  const value = editor.value
  if (!value) return
  await openFile({
    name: value.name,
    path: value.path,
    type: 'file',
    size: value.size,
    modifiedAt: value.modifiedAt,
    hidden: false,
  })
}

function closeEditor() {
  if (editorDirty.value && !window.confirm(t('files.editor.discard'))) return
  editor.value = null
  editorOriginal.value = ''
  editorError.value = ''
}

function download(entry: { path: string; name: string }) {
  const link = document.createElement('a')
  link.href = `/api/files/download?path=${encodeURIComponent(entry.path)}`
  link.download = entry.name
  document.body.appendChild(link)
  link.click()
  link.remove()
}

function openMkdir() {
  dialog.value = { mode: 'mkdir' }
  dialogValue.value = ''
}

function openRename(entry: FileEntry) {
  dialog.value = { mode: 'rename', entry }
  dialogValue.value = entry.name
}

async function submitDialog() {
  if (!dialog.value || dialogBusy.value) return
  const name = dialogValue.value.trim()
  if (!name || name.includes('/') || name.includes('\\')) {
    ui.notify('warning', t('files.invalidName'))
    return
  }
  dialogBusy.value = true
  try {
    if (dialog.value.mode === 'mkdir') {
      await post('/api/files/mkdir', { path: joinPath(currentPath.value, name) })
      ui.notify('success', t('files.folderCreated'), name)
    } else if (dialog.value.entry) {
      await post('/api/files/rename', {
        from: dialog.value.entry.path,
        to: joinPath(currentPath.value, name),
      })
      ui.notify('success', t('files.renamed'), name)
    }
    dialog.value = null
    await refresh()
  } catch (error) {
    ui.toastError(error, t('files.operationFailed'))
  } finally {
    dialogBusy.value = false
  }
}

async function remove(entry: FileEntry) {
  if (!canDelete.value) return
  if (!window.confirm(t('files.deleteConfirm', { name: entry.name }))) return
  try {
    await post('/api/files/delete', { path: entry.path })
    ui.notify('success', t('files.trashed'), entry.name)
    await refresh()
  } catch (error) {
    ui.toastError(error, t('files.operationFailed'))
  }
}

function chooseUpload() {
  fileInput.value?.click()
}

async function uploadOne(file: File) {
  const target = joinPath(currentPath.value, file.name)
  const init = await post<{ ok: boolean; uploadId: string }>('/api/files/upload/init', {
    path: target,
    size: file.size,
  })
  const id = init.uploadId
  const chunkSize = 4 * 1024 * 1024
  if (file.size === 0) {
    await api(`/api/files/upload/${id}`, {
      method: 'PUT',
      body: new Blob([]),
      headers: {
        'content-type': 'application/octet-stream',
        'x-upload-offset': '0',
        'x-upload-final': '1',
      },
    })
    return
  }
  let offset = 0
  while (offset < file.size) {
    const end = Math.min(offset + chunkSize, file.size)
    const final = end >= file.size
    uploadLabel.value = `${file.name} · ${Math.round((end / file.size) * 100)}%`
    await api(`/api/files/upload/${id}`, {
      method: 'PUT',
      body: file.slice(offset, end),
      headers: {
        'content-type': 'application/octet-stream',
        'x-upload-offset': String(offset),
        'x-upload-final': final ? '1' : '0',
      },
    })
    offset = end
  }
}

async function onUploadFiles(event: Event) {
  const input = event.target as HTMLInputElement
  const files = Array.from(input.files || [])
  input.value = ''
  if (!files.length || !canWrite.value) return
  uploading.value = true
  uploadLabel.value = ''
  try {
    for (const file of files) await uploadOne(file)
    ui.notify('success', t('files.uploadDone'), t('files.uploadCount', { count: files.length }))
    await refresh()
  } catch (error) {
    ui.toastError(error, t('files.uploadFailed'))
  } finally {
    uploading.value = false
    uploadLabel.value = ''
  }
}

async function loadTrash() {
  loading.value = true
  errorText.value = ''
  try {
    const response = await get<{ ok: boolean; entries: TrashEntry[] }>('/api/files/trash')
    trashEntries.value = response.entries || []
    view.value = 'trash'
  } catch (error) {
    errorText.value = errorMessage(error)
  } finally {
    loading.value = false
  }
}

function showFiles() {
  view.value = 'files'
  void navigate(currentPath.value)
}

async function restore(entry: TrashEntry) {
  try {
    await post('/api/files/trash/restore', { id: entry.id })
    ui.notify('success', t('files.restored'), entry.name)
    await loadTrash()
  } catch (error) {
    ui.toastError(error, t('files.operationFailed'))
  }
}

async function purge(entry: TrashEntry) {
  if (!window.confirm(t('files.purgeConfirm', { name: entry.name }))) return
  try {
    await post('/api/files/trash/purge', { id: entry.id })
    ui.notify('success', t('files.purged'), entry.name)
    await loadTrash()
  } catch (error) {
    ui.toastError(error, t('files.operationFailed'))
  }
}

function onEditorKeydown(event: KeyboardEvent) {
  if ((event.ctrlKey || event.metaKey) && event.key.toLowerCase() === 's') {
    event.preventDefault()
    void saveEditor()
  }
  if (event.key === 'Escape') {
    event.preventDefault()
    closeEditor()
  }
}

onMounted(() => {
  void loadRoots()
})

onBeforeUnmount(() => {
  editor.value = null
})
</script>

<template>
  <div class="files-app">
    <div class="files__bar">
      <button class="files__icon-button" type="button" :title="t('files.up')" :disabled="!canGoUp" @click="goUp">
        <Icon name="arrow-up" :size="16" />
      </button>
      <select v-if="roots.length > 1" v-model="rootPath" class="files__root" @change="changeRoot">
        <option v-for="root in roots" :key="root.path" :value="root.path">
          {{ root.name }} · {{ root.path }}
        </option>
      </select>
      <span v-else-if="roots.length === 1" class="files__root-static" :title="roots[0].path">
        <Icon name="folder" :size="14" />{{ roots[0].name }}
      </span>
      <span class="files__path" :title="currentPath">{{ currentPath || t('files.noRoots.title') }}</span>
      <span v-if="unrestricted" class="files__badge">{{ t('files.unrestricted') }}</span>
      <button class="files__icon-button" type="button" :title="t('files.refresh')" @click="refresh">
        <Icon name="refresh" :size="16" />
      </button>
      <template v-if="canWrite && view === 'files' && currentPath">
        <button class="files__action" type="button" @click="openMkdir">
          <Icon name="plus" :size="15" /><span>{{ t('files.newFolder') }}</span>
        </button>
        <button class="files__action" type="button" :disabled="uploading" @click="chooseUpload">
          <Icon name="upload" :size="15" /><span>{{ t('files.upload') }}</span>
        </button>
      </template>
      <button
        v-if="canDelete"
        class="files__action"
        :class="{ 'files__action--active': view === 'trash' }"
        type="button"
        @click="view === 'trash' ? showFiles() : loadTrash()"
      >
        <Icon name="trash" :size="15" />
        <span>{{ view === 'trash' ? t('files.backToFiles') : t('files.trash') }}</span>
      </button>
    </div>

    <div v-if="uploading" class="files__progress">
      <span class="files__spinner" />
      <span>{{ uploadLabel || t('files.uploading') }}</span>
    </div>
    <div v-if="errorText" class="files__error">{{ errorText }}</div>

    <div v-if="noRoots" class="files__empty">
      <Icon name="lock" :size="34" />
      <strong>{{ t('files.noRoots.title') }}</strong>
      <p>{{ t('files.noRoots.body') }}</p>
    </div>

    <div v-else-if="loading" class="files__empty">
      <span class="files__spinner" />
      <p>{{ t('files.loading') }}</p>
    </div>

    <div v-else-if="view === 'trash'" class="files__list">
      <div class="files__head files__head--trash">
        <span>{{ t('files.name') }}</span>
        <span>{{ t('files.originalPath') }}</span>
        <span>{{ t('files.deletedAt') }}</span>
        <span>{{ t('files.actions') }}</span>
      </div>
      <div v-for="entry in trashEntries" :key="entry.id" class="files__row files__row--trash">
        <span class="files__name"><Icon name="trash" :size="16" />{{ entry.name }}</span>
        <span class="files__meta" :title="entry.originalPath">{{ entry.originalPath }}</span>
        <span class="files__meta">{{ formatDate(entry.deletedAt) }}</span>
        <span class="files__row-actions">
          <button class="files__icon-button" type="button" :title="t('files.restore')" @click="restore(entry)">
            <Icon name="refresh" :size="15" />
          </button>
          <button class="files__icon-button files__icon-button--danger" type="button" :title="t('files.purge')" @click="purge(entry)">
            <Icon name="trash" :size="15" />
          </button>
        </span>
      </div>
      <div v-if="!trashEntries.length" class="files__empty files__empty--inline">
        <Icon name="trash" :size="28" />
        <p>{{ t('files.trashEmpty') }}</p>
      </div>
    </div>

    <div v-else class="files__list">
      <div class="files__head">
        <span>{{ t('files.name') }}</span>
        <span>{{ t('files.size') }}</span>
        <span>{{ t('files.modified') }}</span>
        <span>{{ t('files.actions') }}</span>
      </div>
      <div
        v-for="entry in entries"
        :key="entry.path"
        class="files__row"
        :class="{ 'files__row--hidden': entry.hidden }"
        :title="entry.path"
        @click="open(entry)"
      >
        <span class="files__name">
          <Icon :name="entryIcon(entry)" :size="16" />
          <span class="files__name-text">{{ entry.name }}</span>
        </span>
        <span class="files__meta">{{ entry.type === 'dir' ? '—' : formatSize(entry.size) }}</span>
        <span class="files__meta">{{ formatDate(entry.modifiedAt) }}</span>
        <span class="files__row-actions" @click.stop>
          <button v-if="entry.type !== 'dir'" class="files__icon-button" type="button" :title="t('files.download')" @click="download(entry)">
            <Icon name="download" :size="15" />
          </button>
          <button v-if="canWrite" class="files__icon-button" type="button" :title="t('files.rename')" @click="openRename(entry)">
            <Icon name="edit" :size="15" />
          </button>
          <button v-if="canDelete" class="files__icon-button files__icon-button--danger" type="button" :title="t('files.delete')" @click="remove(entry)">
            <Icon name="trash" :size="15" />
          </button>
        </span>
      </div>
      <div v-if="!entries.length" class="files__empty files__empty--inline">
        <Icon name="folder" :size="28" />
        <p>{{ t('files.empty') }}</p>
      </div>
      <div v-if="truncated" class="files__truncated">{{ t('files.truncated') }}</div>
    </div>

    <input ref="fileInput" class="files__file" type="file" multiple @change="onUploadFiles" />

    <div v-if="editor" class="files-editor">
      <header class="files-editor__head">
        <div class="files-editor__title">
          <Icon :name="editor.binary ? 'file' : 'file-text'" :size="16" />
          <strong>{{ editor.name }}</strong>
          <span v-if="editorDirty" class="files-editor__dirty">{{ t('files.editor.unsaved') }}</span>
          <small>{{ editor.path }}</small>
        </div>
        <div class="files-editor__actions">
          <button class="files__action" type="button" @click="download(editor)">
            <Icon name="download" :size="15" /><span>{{ t('files.download') }}</span>
          </button>
          <button
            v-if="!editor.binary"
            class="files__action files__action--primary"
            type="button"
            :disabled="saving || !editorDirty"
            @click="saveEditor"
          >
            <Icon name="check" :size="15" /><span>{{ saving ? t('files.saving') : t('files.save') }}</span>
          </button>
          <button class="files__icon-button" type="button" :title="t('files.close')" @click="closeEditor">
            <Icon name="close" :size="16" />
          </button>
        </div>
      </header>

      <div v-if="editorError" class="files-editor__error">
        <span>{{ editorError }}</span>
        <button class="files__action" type="button" @click="reloadEditor">{{ t('files.editor.reload') }}</button>
      </div>

      <div v-if="editor.binary" class="files-editor__binary">
        <img v-if="imagePreview" :src="imagePreview" :alt="editor.name" />
        <template v-else>
          <Icon name="file" :size="38" />
          <strong>{{ t('files.editor.binary') }}</strong>
          <p>{{ t('files.editor.binaryBody', { size: formatSize(editor.size) }) }}</p>
          <button class="button button--sm" type="button" @click="download(editor)">
            {{ t('files.download') }}
          </button>
        </template>
      </div>

      <textarea
        v-else
        v-model="editor.content"
        class="files-editor__text"
        spellcheck="false"
        :aria-label="editor.name"
        @keydown="onEditorKeydown"
      />
    </div>

    <div v-if="dialog" class="files-dialog">
      <div class="files-dialog__card">
        <h3>{{ dialog.mode === 'mkdir' ? t('files.newFolderTitle') : t('files.renameTitle') }}</h3>
        <input
          v-model="dialogValue"
          class="files-dialog__input"
          :placeholder="dialog.mode === 'mkdir' ? t('files.folderName') : t('files.fileName')"
          autofocus
          @keydown.enter="submitDialog"
          @keydown.esc="dialog = null"
        />
        <div class="files-dialog__actions">
          <button class="button button--ghost button--sm" type="button" @click="dialog = null">
            {{ t('files.cancel') }}
          </button>
          <button class="button button--primary button--sm" type="button" :disabled="dialogBusy" @click="submitDialog">
            {{ dialog.mode === 'mkdir' ? t('files.create') : t('files.rename') }}
          </button>
        </div>
      </div>
    </div>
  </div>
</template>

<style scoped>
.files-app {
  position: relative;
  display: flex;
  flex-direction: column;
  height: 100%;
  min-height: 0;
  background: var(--panel-soft);
  color: var(--text);
}

.files__bar {
  display: flex;
  align-items: center;
  gap: 7px;
  padding: 8px 10px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  flex: 0 0 auto;
  flex-wrap: wrap;
}

.files__icon-button,
.files__action {
  display: inline-flex;
  align-items: center;
  justify-content: center;
  gap: 5px;
  height: 30px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 11.5px;
  cursor: pointer;
}

.files__icon-button {
  width: 30px;
  padding: 0;
  flex: 0 0 auto;
}

.files__action {
  padding: 0 9px;
}

.files__icon-button:hover:not(:disabled),
.files__action:hover:not(:disabled) {
  border-color: var(--border-strong);
  background: var(--panel-hover);
}

.files__icon-button:disabled,
.files__action:disabled {
  opacity: 0.45;
  cursor: not-allowed;
}

.files__icon-button--danger {
  color: var(--danger);
}

.files__icon-button--danger:hover {
  border-color: rgba(var(--danger-rgb), 0.4);
  background: rgba(var(--danger-rgb), 0.12);
}

.files__action--primary {
  border-color: rgba(var(--accent-rgb), 0.4);
  background: rgba(var(--accent-rgb), 0.12);
  color: var(--accent);
}

.files__action--active {
  border-color: rgba(var(--warn-rgb), 0.4);
  background: rgba(var(--warn-rgb), 0.12);
  color: var(--warn);
}

.files__root {
  height: 30px;
  max-width: 210px;
  padding: 0 7px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 11.5px;
}

.files__root-static {
  display: inline-flex;
  align-items: center;
  gap: 5px;
  max-width: 170px;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--muted);
  font-size: 11px;
}

.files__path {
  flex: 1;
  min-width: 120px;
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--muted);
  font-family: var(--font-mono);
  font-size: 11px;
}

.files__badge {
  padding: 2px 7px;
  border: 1px solid rgba(var(--warn-rgb), 0.3);
  border-radius: 999px;
  background: rgba(var(--warn-rgb), 0.1);
  color: var(--warn);
  font-size: 9px;
  font-weight: 700;
  letter-spacing: 0.04em;
  text-transform: uppercase;
  flex: 0 0 auto;
}

.files__progress {
  display: flex;
  align-items: center;
  gap: 8px;
  padding: 6px 12px;
  border-bottom: 1px solid var(--border);
  background: rgba(var(--accent-rgb), 0.06);
  color: var(--accent);
  font-size: 11.5px;
  flex: 0 0 auto;
}

.files__error {
  padding: 7px 12px;
  border-bottom: 1px solid rgba(var(--danger-rgb), 0.3);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
  font-size: 11.5px;
  flex: 0 0 auto;
}

.files__list {
  flex: 1;
  min-height: 0;
  overflow: auto;
}

.files__head,
.files__row {
  display: grid;
  grid-template-columns: minmax(0, 1fr) 90px 140px 104px;
  align-items: center;
  gap: 10px;
  padding: 0 12px;
}

.files__head {
  position: sticky;
  top: 0;
  z-index: 2;
  height: 32px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  color: var(--faint);
  font-size: 9.5px;
  font-weight: 700;
  letter-spacing: 0.08em;
  text-transform: uppercase;
}

.files__row {
  min-height: 40px;
  border-bottom: 1px solid rgba(148, 163, 184, 0.07);
  cursor: pointer;
}

.files__row:hover {
  background: var(--panel-hover);
}

.files__row--hidden .files__name-text {
  opacity: 0.62;
}

.files__name {
  display: flex;
  align-items: center;
  gap: 8px;
  min-width: 0;
  color: var(--text);
  font-size: 12px;
}

.files__name-text {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.files__meta {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--muted);
  font-size: 11px;
  font-variant-numeric: tabular-nums;
}

.files__row-actions {
  display: flex;
  align-items: center;
  justify-content: flex-end;
  gap: 3px;
}

.files__row-actions .files__icon-button {
  width: 26px;
  height: 26px;
}

.files__head--trash,
.files__row--trash {
  grid-template-columns: minmax(0, 0.9fr) minmax(0, 1.2fr) 120px 76px;
}

.files__empty {
  flex: 1;
  min-height: 220px;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 26px;
  color: var(--muted);
  text-align: center;
}

.files__empty strong {
  color: var(--text);
  font-size: 14px;
}

.files__empty p {
  margin: 0;
  max-width: 430px;
  font-size: 12px;
  line-height: 1.65;
}

.files__empty--inline {
  min-height: 180px;
}

.files__spinner {
  width: 20px;
  height: 20px;
  border: 2px solid var(--border-strong);
  border-top-color: var(--accent);
  border-radius: 50%;
  animation: files-spin 0.8s linear infinite;
}

.files__truncated {
  padding: 10px 12px;
  color: var(--warn);
  font-size: 11px;
}

.files__file {
  display: none;
}

.files-editor {
  position: absolute;
  inset: 0;
  z-index: 8;
  display: flex;
  flex-direction: column;
  min-height: 0;
  background: var(--panel-soft);
}

.files-editor__head {
  display: flex;
  align-items: center;
  gap: 10px;
  padding: 8px 12px;
  border-bottom: 1px solid var(--border);
  background: var(--panel);
  flex: 0 0 auto;
}

.files-editor__title {
  display: flex;
  align-items: center;
  gap: 8px;
  min-width: 0;
  flex: 1;
  font-size: 12px;
}

.files-editor__title strong {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
}

.files-editor__title small {
  overflow: hidden;
  text-overflow: ellipsis;
  white-space: nowrap;
  color: var(--faint);
  font-family: var(--font-mono);
  font-size: 10px;
}

.files-editor__dirty {
  padding: 1px 6px;
  border-radius: 999px;
  background: rgba(var(--warn-rgb), 0.14);
  color: var(--warn);
  font-size: 9px;
  font-weight: 700;
}

.files-editor__actions {
  display: flex;
  align-items: center;
  gap: 5px;
  flex: 0 0 auto;
}

.files-editor__error {
  display: flex;
  align-items: center;
  justify-content: space-between;
  gap: 10px;
  padding: 7px 12px;
  border-bottom: 1px solid rgba(var(--danger-rgb), 0.3);
  background: rgba(var(--danger-rgb), 0.1);
  color: var(--danger);
  font-size: 11.5px;
}

.files-editor__text {
  flex: 1;
  min-height: 0;
  width: 100%;
  padding: 12px 14px;
  border: 0;
  outline: 0;
  resize: none;
  background: var(--panel-soft);
  color: var(--text);
  font-family: var(--font-mono);
  font-size: 12.5px;
  line-height: 1.65;
  tab-size: 2;
}

.files-editor__binary {
  flex: 1;
  min-height: 0;
  display: flex;
  flex-direction: column;
  align-items: center;
  justify-content: center;
  gap: 10px;
  padding: 20px;
  overflow: auto;
  color: var(--muted);
  text-align: center;
}

.files-editor__binary img {
  max-width: 100%;
  max-height: 100%;
  object-fit: contain;
  border-radius: 10px;
  background: var(--panel);
}

.files-editor__binary p {
  margin: 0;
  font-size: 12px;
}

.files-dialog {
  position: absolute;
  inset: 0;
  z-index: 9;
  display: grid;
  place-items: center;
  padding: 20px;
  background: rgba(2, 5, 9, 0.42);
}

.files-dialog__card {
  width: min(380px, 100%);
  padding: 18px;
  border: 1px solid var(--border-strong);
  border-radius: 14px;
  background: var(--panel);
  box-shadow: 0 24px 70px rgba(0, 0, 0, 0.4);
}

.files-dialog__card h3 {
  margin: 0 0 12px;
  color: var(--text-strong);
  font-size: 15px;
}

.files-dialog__input {
  width: 100%;
  height: 36px;
  padding: 0 10px;
  border: 1px solid var(--border);
  border-radius: 8px;
  background: var(--panel-soft);
  color: var(--text);
  font-size: 12.5px;
}

.files-dialog__input:focus {
  outline: 2px solid rgba(var(--accent-rgb), 0.35);
  border-color: rgba(var(--accent-rgb), 0.45);
}

.files-dialog__actions {
  display: flex;
  justify-content: flex-end;
  gap: 8px;
  margin-top: 14px;
}

@keyframes files-spin {
  to {
    transform: rotate(360deg);
  }
}

@media (max-width: 767px) {
  .files__bar {
    gap: 5px;
    padding: 7px 8px;
  }

  .files__action span {
    display: none;
  }

  .files__action {
    width: 32px;
    padding: 0;
  }

  .files__path {
    order: 10;
    flex-basis: 100%;
    min-width: 0;
    padding: 2px 2px 0;
    font-size: 10.5px;
  }

  .files__head,
  .files__row {
    grid-template-columns: minmax(0, 1fr) 76px;
    padding: 0 9px;
  }

  .files__head span:nth-child(2),
  .files__head span:nth-child(3),
  .files__row > .files__meta:nth-child(2),
  .files__row > .files__meta:nth-child(3) {
    display: none;
  }

  .files__head--trash,
  .files__row--trash {
    grid-template-columns: minmax(0, 1fr) 76px;
  }

  .files__head--trash span:nth-child(2),
  .files__head--trash span:nth-child(3),
  .files__row--trash .files__meta {
    display: none;
  }

  .files-editor__title small {
    display: none;
  }
}
</style>
