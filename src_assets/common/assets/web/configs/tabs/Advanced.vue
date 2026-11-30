<script setup>
import { ref } from 'vue'
import PlatformLayout from '../../PlatformLayout.vue'
import Checkbox from '../../Checkbox.vue'

const props = defineProps([
  'platform',
  'config',
  'global_prep_cmd'
])

const config = ref(props.config)
</script>

<template>
  <div class="config-page">
    <!-- FEC Percentage -->
    <div class="mb-3">
      <label for="fec_percentage" class="form-label">{{ $t('config.fec_percentage') }}</label>
      <input type="text" class="form-control" id="fec_percentage" placeholder="20" v-model="config.fec_percentage" />
      <div class="form-text">{{ $t('config.fec_percentage_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Adaptive Bitrate -->
    <Checkbox class="mb-3"
              id="abr_enabled"
              locale-prefix="config"
              v-model="config.abr_enabled"
              default="false"
    ></Checkbox>

    <!-- Sunshine-NOAH: Adaptive Bitrate Minimum -->
    <div class="mb-3">
      <label for="abr_min_kbps" class="form-label">{{ $t('config.abr_min_kbps') }}</label>
      <input type="number" class="form-control" id="abr_min_kbps" placeholder="2000" min="1" v-model="config.abr_min_kbps" />
      <div class="form-text">{{ $t('config.abr_min_kbps_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Adaptive FEC Minimum -->
    <div class="mb-3">
      <label for="abr_fec_min" class="form-label">{{ $t('config.abr_fec_min') }}</label>
      <input type="number" class="form-control" id="abr_fec_min" placeholder="-1" min="-1" max="255" v-model="config.abr_fec_min" />
      <div class="form-text">{{ $t('config.abr_fec_min_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Adaptive FEC Maximum -->
    <div class="mb-3">
      <label for="abr_fec_max" class="form-label">{{ $t('config.abr_fec_max') }}</label>
      <input type="number" class="form-control" id="abr_fec_max" placeholder="-1" min="-1" max="255" v-model="config.abr_fec_max" />
      <div class="form-text">{{ $t('config.abr_fec_max_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Adaptive Bitrate Metrics -->
    <div class="mb-3">
      <label for="abr_metrics_path" class="form-label">{{ $t('config.abr_metrics_path') }}</label>
      <input type="text" class="form-control" id="abr_metrics_path" placeholder="abr-metrics" v-model="config.abr_metrics_path" />
      <div class="form-text">{{ $t('config.abr_metrics_path_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Video Send Pacing -->
    <div class="mb-3">
      <label for="noah_pacing_mbps" class="form-label">{{ $t('config.noah_pacing_mbps') }}</label>
      <input type="number" class="form-control" id="noah_pacing_mbps" placeholder="0" min="0" v-model="config.noah_pacing_mbps" />
      <div class="form-text">{{ $t('config.noah_pacing_mbps_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: RFI reference frames -->
    <div class="mb-3">
      <label for="noah_rfi_dpb_frames" class="form-label">{{ $t('config.noah_rfi_dpb_frames') }}</label>
      <input type="number" class="form-control" id="noah_rfi_dpb_frames" placeholder="0" min="0" max="16" v-model="config.noah_rfi_dpb_frames" />
      <div class="form-text">{{ $t('config.noah_rfi_dpb_frames_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Stream unlock -->
    <Checkbox class="mb-3"
              id="noah_unlock"
              locale-prefix="config"
              v-model="config.noah_unlock"
              default="false"
    ></Checkbox>

    <!-- Sunshine-NOAH: Stream unlock timeout -->
    <div class="mb-3">
      <label for="noah_unlock_timeout" class="form-label">{{ $t('config.noah_unlock_timeout') }}</label>
      <input type="number" class="form-control" id="noah_unlock_timeout" placeholder="45" min="1" max="600" v-model="config.noah_unlock_timeout" />
      <div class="form-text">{{ $t('config.noah_unlock_timeout_desc') }}</div>
    </div>

    <!-- Sunshine-NOAH: Lock again after the stream -->
    <Checkbox class="mb-3"
              id="noah_unlock_relock"
              locale-prefix="config"
              v-model="config.noah_unlock_relock"
              default="true"
    ></Checkbox>

    <!-- Quantization Parameter -->
    <div class="mb-3">
      <label for="qp" class="form-label">{{ $t('config.qp') }}</label>
      <input type="number" class="form-control" id="qp" placeholder="28" v-model="config.qp" />
      <div class="form-text">{{ $t('config.qp_desc') }}</div>
    </div>

    <!-- Min Threads -->
    <div class="mb-3">
      <label for="min_threads" class="form-label">{{ $t('config.min_threads') }}</label>
      <input type="number" class="form-control" id="min_threads" placeholder="2" min="1" v-model="config.min_threads" />
      <div class="form-text">{{ $t('config.min_threads_desc') }}</div>
    </div>

    <!-- HEVC Support -->
    <div class="mb-3">
      <label for="hevc_mode" class="form-label">{{ $t('config.hevc_mode') }}</label>
      <select id="hevc_mode" class="form-select" v-model="config.hevc_mode">
        <option value="0">{{ $t('config.hevc_mode_0') }}</option>
        <option value="1">{{ $t('config.hevc_mode_1') }}</option>
        <option value="2">{{ $t('config.hevc_mode_2') }}</option>
        <option value="3">{{ $t('config.hevc_mode_3') }}</option>
      </select>
      <div class="form-text">{{ $t('config.hevc_mode_desc') }}</div>
    </div>

    <!-- AV1 Support -->
    <div class="mb-3">
      <label for="av1_mode" class="form-label">{{ $t('config.av1_mode') }}</label>
      <select id="av1_mode" class="form-select" v-model="config.av1_mode">
        <option value="0">{{ $t('config.av1_mode_0') }}</option>
        <option value="1">{{ $t('config.av1_mode_1') }}</option>
        <option value="2">{{ $t('config.av1_mode_2') }}</option>
        <option value="3">{{ $t('config.av1_mode_3') }}</option>
      </select>
      <div class="form-text">{{ $t('config.av1_mode_desc') }}</div>
    </div>

    <!-- Capture -->
    <div class="mb-3" v-if="platform !== 'macos'">
      <label for="capture" class="form-label">{{ $t('config.capture') }}</label>
      <select id="capture" class="form-select" v-model="config.capture">
        <option value="">{{ $t('_common.autodetect') }}</option>
        <PlatformLayout :platform="platform">
          <template #freebsd>
            <option value="wlr">wlroots</option>
            <option value="x11">X11</option>
            <option value="portal">XDG Portal</option>
          </template>
          <template #linux>
            <option value="nvfbc">NvFBC</option>
            <option value="wlr">wlroots</option>
            <option value="kms">KMS</option>
            <option value="x11">X11</option>
            <option value="kwin">KWin Screencast</option>
            <option value="portal">XDG Portal</option>
          </template>
          <template #windows>
            <option value="ddx">Desktop Duplication API</option>
            <option value="wgc">Windows.Graphics.Capture {{ $t('_common.beta') }}</option>
          </template>
        </PlatformLayout>
      </select>
      <div class="form-text">{{ $t('config.capture_desc') }}</div>
    </div>

    <!-- Encoder -->
    <div class="mb-3">
      <label for="encoder" class="form-label">{{ $t('config.encoder') }}</label>
      <select id="encoder" class="form-select" v-model="config.encoder">
        <option value="">{{ $t('_common.autodetect') }}</option>
        <PlatformLayout :platform="platform">
          <template #windows>
            <option value="nvenc">NVIDIA NVENC</option>
            <option value="quicksync">Intel QuickSync</option>
            <option value="amdvce">AMD AMF/VCE</option>
          </template>
          <template #freebsd>
            <option value="vulkan">Vulkan</option>
            <option value="vaapi">VA-API</option>
          </template>
          <template #linux>
            <option value="nvenc">NVIDIA NVENC</option>
            <option value="vaapi">VA-API</option>
            <option value="vulkan">Vulkan</option>
          </template>
          <template #macos>
            <option value="videotoolbox">VideoToolbox</option>
          </template>
        </PlatformLayout>
        <option value="software">{{ $t('config.encoder_software') }}</option>
      </select>
      <div class="form-text">{{ $t('config.encoder_desc') }}</div>
    </div>

  </div>
</template>

<style scoped>

</style>
