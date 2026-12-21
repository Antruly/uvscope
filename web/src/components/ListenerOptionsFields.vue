<script setup lang="ts">
import { computed } from 'vue'
import Icon from './Icon.vue'
import { cacheLimitToBytes, type ListenerFormState, type ManagedCertificate } from '../lib/listeners'
import { formatBytes } from '../lib/binary'
import { useI18nStore } from '../stores/i18n'

defineOptions({ name: 'ListenerOptionsFields' })

const props = withDefaults(
  defineProps<{
    form: ListenerFormState
    mode: 'create' | 'edit'
    certificates: ManagedCertificate[]
    certLoading?: boolean
    certError?: string
    hasCertKey?: boolean
    captureBytes?: number
    limitBytes?: number
  }>(),
  {
    certLoading: false,
    certError: '',
    hasCertKey: false,
    captureBytes: 0,
    limitBytes: undefined,
  },
)

const emit = defineEmits<{ 'open-tls': [] }>()

const i18n = useI18nStore()
const t = i18n.t

const missingForwardTarget = computed(
  () =>
    props.form.intercept !== '' &&
    (!props.form.forwardHost.trim() || !(props.form.forwardPort > 0)),
)

const usageLimit = computed(
  () => props.limitBytes ?? cacheLimitToBytes(props.form.cacheLimitValue, props.form.cacheLimitUnit),
)

const usagePercent = computed(() => {
  if (!usageLimit.value || usageLimit.value <= 0) return 0
  return Math.max(0, Math.min(100, ((props.captureBytes ?? 0) / usageLimit.value) * 100))
})

function onTransportChange() {
  if (props.form.transport === 'udp') props.form.intercept = ''
}
</script>

<template>
  <div class="listener-options">
    <div class="listener-options__head">
      <span class="eyebrow">{{ t('listeners.configure.eyebrow') }}</span>
    </div>

    <div class="form-grid listener-options__grid">
      <label class="field field--grow">
        <span>{{ t('listeners.forward.host') }}</span>
        <input
          v-model="form.forwardHost"
          class="mono"
          :placeholder="t('listeners.forward.placeholder')"
          spellcheck="false"
        />
      </label>
      <label class="field field--port">
        <span>{{ t('listeners.forward.port') }}</span>
        <input v-model.number="form.forwardPort" type="number" min="1" max="65535" class="mono" />
      </label>
    </div>
    <p class="muted listener-options__hint">{{ t('listeners.forward.hint') }}</p>

    <div class="listener-options__row">
      <label class="listener-check listener-check--block">
        <input v-model="form.sniff" type="checkbox" />
        <span>
          <strong>{{ t('listeners.sniff.label') }}</strong>
          <small>{{ t('listeners.sniff.hint') }}</small>
        </span>
      </label>
      <label class="field listener-intercept-field">
        <span>{{ t('listeners.intercept.label') }}</span>
        <select v-model="form.intercept" class="select" :disabled="form.transport !== 'tcp'">
          <option value="">{{ t('listeners.intercept.none') }}</option>
          <option value="https">{{ t('listeners.intercept.https') }}</option>
          <option value="mysql-tls">{{ t('listeners.intercept.mysqlTls') }}</option>
        </select>
      </label>
    </div>
    <p v-if="form.transport !== 'tcp'" class="muted listener-options__hint">
      {{ t('listeners.intercept.udpHint') }}
    </p>
    <p v-else class="muted listener-options__hint">{{ t('listeners.intercept.hint') }}</p>
    <div v-if="missingForwardTarget" class="inline-alert inline-alert--warning">
      <Icon name="alert" :size="16" />
      <span>{{ t('listeners.notify.interceptTargetRequired') }}</span>
    </div>

    <div v-if="form.intercept" class="listener-options__section">
      <div class="listener-options__section-head">
        <strong>{{ t('listeners.cert.label') }}</strong>
        <span v-if="mode === 'edit'" class="chip" :class="hasCertKey ? 'chip--accent' : ''">
          {{ hasCertKey ? t('listeners.cert.hasCertKey') : t('listeners.cert.noCertKey') }}
        </span>
      </div>
      <div class="form-grid">
        <label class="field field--grow">
          <span>{{ t('listeners.cert.source') }}</span>
          <select v-model="form.certSource" class="select">
            <option v-if="mode === 'edit'" value="keep">{{ t('listeners.cert.keep') }}</option>
            <option value="ephemeral">{{ t('listeners.cert.ephemeral') }}</option>
            <option value="managed">{{ t('listeners.cert.managed') }}</option>
            <option value="pem">{{ t('listeners.cert.pem') }}</option>
          </select>
        </label>
        <label v-if="form.certSource === 'managed'" class="field field--grow">
          <span>{{ t('listeners.cert.managedSelect') }}</span>
          <select v-model="form.certId" class="select" :disabled="certLoading || !certificates.length">
            <option value="">{{ t('listeners.cert.managedPlaceholder') }}</option>
            <option v-for="cert in certificates" :key="cert.id" :value="cert.id">
              {{ cert.name }} · {{ cert.subject || cert.id }}{{ cert.expired ? ` · ${t('listeners.cert.expired')}` : '' }}
            </option>
          </select>
        </label>
      </div>

      <p v-if="form.certSource === 'keep'" class="muted listener-options__hint">
        {{ t('listeners.cert.keepHint') }}
      </p>
      <p v-else-if="form.certSource === 'ephemeral'" class="muted listener-options__hint">
        {{ t('listeners.cert.ephemeralHint') }}
      </p>
      <p v-else-if="form.certSource === 'managed'" class="muted listener-options__hint">
        {{ t('listeners.cert.managedHint') }}
      </p>

      <template v-if="form.certSource === 'managed'">
        <div v-if="certLoading" class="listener-cert-status">
          <span class="spinner spinner--sm" />
          <span>{{ t('listeners.cert.loading') }}</span>
        </div>
        <div v-else-if="certError" class="inline-alert inline-alert--danger">
          <Icon name="alert" :size="16" />
          <span>{{ t('listeners.cert.loadFailed') }}: {{ certError }}</span>
        </div>
        <div v-else-if="!certificates.length" class="inline-alert">
          <Icon name="lock" :size="16" />
          <span>{{ t('listeners.cert.noManaged') }}</span>
          <button type="button" class="link-button" @click="emit('open-tls')">
            {{ t('listeners.cert.openTls') }}
          </button>
        </div>
      </template>

      <template v-if="form.certSource === 'pem'">
        <div class="form-grid listener-pem-grid">
          <label class="field field--grow">
            <span>{{ t('listeners.cert.certPem') }}</span>
            <textarea
              v-model="form.certPem"
              class="code-input code-input--short"
              spellcheck="false"
              placeholder="-----BEGIN CERTIFICATE-----"
            />
          </label>
          <label class="field field--grow">
            <span>{{ t('listeners.cert.keyPem') }}</span>
            <textarea
              v-model="form.keyPem"
              class="code-input code-input--short"
              spellcheck="false"
              placeholder="-----BEGIN PRIVATE KEY-----"
            />
          </label>
        </div>
        <p class="muted listener-options__hint">{{ t('listeners.cert.pemHint') }}</p>
      </template>
    </div>

    <div class="listener-options__section">
      <div class="form-grid listener-cache-grid">
        <label class="field field--grow">
          <span>{{ t('listeners.cache.label') }}</span>
          <input v-model.number="form.cacheLimitValue" type="number" min="1" step="any" class="mono" />
        </label>
        <label class="field field--port">
          <span>{{ t('listeners.cache.unit') }}</span>
          <select v-model="form.cacheLimitUnit" class="select">
            <option value="KiB">{{ t('listeners.cache.kib') }}</option>
            <option value="MiB">{{ t('listeners.cache.mib') }}</option>
          </select>
        </label>
      </div>
      <p class="muted listener-options__hint">{{ t('listeners.cache.rangeHint') }}</p>
      <div v-if="mode === 'edit'" class="listener-cache-usage">
        <div class="listener-cache-usage__head">
          <span>{{ t('listeners.cache.usage', { used: formatBytes(captureBytes ?? 0), limit: formatBytes(usageLimit) }) }}</span>
          <span class="mono">{{ usagePercent.toFixed(0) }}%</span>
        </div>
        <div class="listener-cache-bar"><span :style="{ width: `${usagePercent}%` }" /></div>
      </div>
    </div>
  </div>
</template>
