<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import {
  formatBytes,
  payloadAscii,
  payloadHex,
  payloadIsEmpty,
  payloadLength,
  type BinaryPayload,
} from '../lib/binary'
import { useI18nStore } from '../stores/i18n'

defineOptions({ name: 'BinaryPayloadView' })

const props = defineProps<{ payload?: BinaryPayload }>()

const i18n = useI18nStore()
const t = i18n.t

function defaultMode(payload?: BinaryPayload): 'ascii' | 'hex' {
  if (!payload) return 'ascii'
  return payload.encoding !== 'base64' && typeof payload.text === 'string' ? 'ascii' : 'hex'
}

const mode = ref<'ascii' | 'hex'>(defaultMode(props.payload))

watch(
  () => props.payload,
  (next) => {
    mode.value = defaultMode(next)
  },
)

const empty = computed(() => payloadIsEmpty(props.payload))
const totalLength = computed(() => payloadLength(props.payload))

const displayText = computed(() => {
  if (empty.value) return ''
  const body = mode.value === 'hex' ? payloadHex(props.payload) : payloadAscii(props.payload)
  if (props.payload?.truncated) {
    const marker = t('listeners.captures.fields.bodyTruncated', { length: totalLength.value })
    return body ? `${body}\n${marker}` : marker
  }
  return body
})
</script>

<template>
  <div class="capture-body">
    <div v-if="!empty" class="capture-body__tools">
      <div class="segmented">
        <button
          type="button"
          :class="{ active: mode === 'ascii' }"
          @click="mode = 'ascii'"
        >{{ t('listeners.captures.fields.encodingText') }}</button>
        <button
          type="button"
          :class="{ active: mode === 'hex' }"
          @click="mode = 'hex'"
        >{{ t('listeners.captures.fields.encodingHex') }}</button>
      </div>
      <span class="muted mono capture-body__size">{{ formatBytes(totalLength) }}</span>
    </div>
    <pre v-if="!empty" class="capture-body__pre mono">{{ displayText }}</pre>
    <div v-else class="capture-body__empty muted">{{ t('listeners.captures.fields.emptyBody') }}</div>
  </div>
</template>
