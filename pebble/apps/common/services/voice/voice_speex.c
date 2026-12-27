/* SPDX-FileCopyrightText: 2025 Joshua Jun */
/* SPDX-License-Identifier: Apache-2.0 */

#include <inttypes.h>
#include <string.h>

#include <pbl/kernel/assert.h>
#include <pbl/kernel/heap.h>
#include <pbl/kernel/malloc.h>
#include <pbl/kernel/mutex.h>
#include <pbl/kernel/scratch.h>
#include <pbl/logging/logging.h>

#include <pebble/services/mic_manager.h>
#include <pebble/services/voice/voice_speex.h>
#include <speex/speex.h>
#include <speex/speex_bits.h>
#include <speex/speex_header.h>
#include <speex/speex_stereo.h>

PBL_LOG_MODULE_DECLARE(service_voice, CONFIG_SERVICE_VOICE_LOG_LEVEL);

// External Speex mode declarations
extern const SpeexMode speex_wb_mode;

// Speex bitstream version
#define SPEEX_BITSTREAM_VERSION 4

// Speex encoder state
typedef struct {
  void *enc_state;
  SpeexBits bits;
  SpeexStereoState stereo_state;
  uint32_t frame_size;       // Changed to uint32_t to match transfer info
  uint32_t sample_rate;      // Changed to uint32_t to match transfer info
  uint16_t bit_rate;         // Changed to uint16_t to match transfer info
  uint8_t bitstream_version; // Changed to uint8_t to match transfer info
  uint8_t channels;          // 1 for mono, 2 for stereo
  bool initialized;
  uint8_t *frame_buffer;
  size_t frame_buffer_size;
  char *bits_buffer;
} VoiceSpeexEncoder;

static VoiceSpeexEncoder s_encoder = {};
//! Dictation and app streams both use the encoder, from different tasks. Guards the reference
//! count, and the encoder setup and teardown.
static PBL_MUTEX_DEFINE(s_lock);
static unsigned int s_users;

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
//! The background recording's second microphone. One user, so it is not counted.
static VoiceSpeexEncoder s_second_encoder = {};
//! What must be free before the second encoder is made, with the microphone stopped: recording both
//! takes about 24 KB (this encoder is 8 of it, the microphone's buffers the rest), and the watch
//! needs some left.
#define SECOND_ENCODER_MIN_FREE_BYTES  (36U * 1024U)
#define SECOND_ENCODER_MIN_BLOCK_BYTES (6U * 1024U)
#endif

// Speex configuration
#define SPEEX_SAMPLE_RATE      16000 // 16 kHz wideband
// Setting the bit rate picks the highest quality that fits it and overrides the quality set before:
// 3 at 9800, 5 at 16800. Rates between those and above need a larger NB_ENC_STACK
// (third_party/speex), which Speex overruns without a check.
#define SPEEX_BIT_RATE         VOICE_SPEEX_BIT_RATE
#define SPEEX_QUALITY          6     // Quality level (0-10), overridden by the bit rate
#define SPEEX_COMPLEXITY       1     // Complexity (1-10, lower for embedded)
#define SPEEX_BITS_BUFFER_SIZE 320   // Holds an encoded frame
#define SPEEX_AUDIO_GAIN       3     // Audio gain multiplier (3x)

static bool prv_init_locked(VoiceSpeexEncoder *enc, uint8_t channels) {
  if (enc->initialized) {
    return true;
  }

  memset(enc, 0, sizeof(*enc));

  enc->channels = channels;
  PBL_LOG_DBG("Mic channels: %" PRIu8, enc->channels);

  // Initialize Speex encoder - use wideband mode for 16kHz sample rate
  const SpeexMode *mode = &speex_wb_mode;
  if (!mode) {
    PBL_LOG_ERR("Failed to get Speex wideband mode");
    return false;
  }

  enc->enc_state = speex_encoder_init(mode);
  if (!enc->enc_state) {
    PBL_LOG_ERR("Failed to initialize Speex encoder");
    return false;
  }

  // Initialize bits structure. Its buffer is only touched once per frame, so unlike the encoder
  // state, it costs nothing measurable in the volatile heap.
  enc->bits_buffer = pbl_scratch_zalloc(SPEEX_BITS_BUFFER_SIZE);
  if (!enc->bits_buffer) {
    PBL_LOG_ERR("Failed to allocate Speex bits buffer");
    speex_encoder_destroy(enc->enc_state);
    memset(enc, 0, sizeof(*enc));
    return false;
  }
  speex_bits_init_buffer(&enc->bits, enc->bits_buffer, SPEEX_BITS_BUFFER_SIZE);

  // Initialize stereo state if stereo
  if (enc->channels == 2) {
    enc->stereo_state = (SpeexStereoState)SPEEX_STEREO_STATE_INIT;
  }

  // Get frame size
  speex_encoder_ctl(enc->enc_state, SPEEX_GET_FRAME_SIZE, &enc->frame_size);
  PBL_LOG_DBG("Initial frame size from Speex: %" PRIu32, enc->frame_size);

  // Set encoder parameters
  int tmp = SPEEX_QUALITY;
  speex_encoder_ctl(enc->enc_state, SPEEX_SET_QUALITY, &tmp);

  tmp = SPEEX_COMPLEXITY;
  speex_encoder_ctl(enc->enc_state, SPEEX_SET_COMPLEXITY, &tmp);

  tmp = SPEEX_SAMPLE_RATE;
  speex_encoder_ctl(enc->enc_state, SPEEX_SET_SAMPLING_RATE, &tmp);
  PBL_LOG_DBG("Set sample rate to: %d", tmp);

  tmp = SPEEX_BIT_RATE;
  speex_encoder_ctl(enc->enc_state, SPEEX_SET_BITRATE, &tmp);
  PBL_LOG_DBG("Set bit rate to: %d", tmp);

  // Get actual parameters
  int actual_sample_rate, actual_bit_rate;
  speex_encoder_ctl(enc->enc_state, SPEEX_GET_SAMPLING_RATE, &actual_sample_rate);
  speex_encoder_ctl(enc->enc_state, SPEEX_GET_BITRATE, &actual_bit_rate);

  enc->sample_rate = (uint32_t)actual_sample_rate;
  enc->bit_rate = (uint16_t)actual_bit_rate;

  enc->bitstream_version = SPEEX_BITSTREAM_VERSION;

  // Allocate frame buffer (16-bit samples, multiplied by channel count for stereo)
  enc->frame_buffer_size = enc->frame_size * sizeof(int16_t) * enc->channels;
  enc->frame_buffer = (uint8_t *)pbl_scratch_zalloc(enc->frame_buffer_size);

  if (!enc->frame_buffer) {
    PBL_LOG_ERR("Failed to allocate Speex frame buffer");
    speex_bits_destroy(&enc->bits);
    pbl_scratch_free(enc->bits_buffer);
    speex_encoder_destroy(enc->enc_state);
    memset(enc, 0, sizeof(*enc));
    return false;
  }

  enc->initialized = true;

  PBL_LOG_DBG("Speex encoder initialized: sample_rate=%" PRIu32 ", bit_rate=%" PRIu16
              ", frame_size=%" PRIu32 ", channels=%" PRIu8,
              enc->sample_rate, enc->bit_rate, enc->frame_size, enc->channels);

  // Verify sample rates match
  if (enc->sample_rate != MIC_MANAGER_SAMPLE_RATE) {
    PBL_LOG_WRN("Speex sample rate (%" PRIu32 ") != Mic sample rate (%d)", enc->sample_rate,
                MIC_MANAGER_SAMPLE_RATE);
  }

  return true;
}

static void prv_deinit_locked(VoiceSpeexEncoder *enc) {
  if (!enc->initialized) {
    return;
  }

  if (enc->enc_state) {
    speex_encoder_destroy(enc->enc_state);
    enc->enc_state = nullptr;
  }

  speex_bits_destroy(&enc->bits);
  pbl_scratch_free(enc->bits_buffer);

  if (enc->frame_buffer) {
    pbl_scratch_free(enc->frame_buffer);
    enc->frame_buffer = nullptr;
  }

  memset(enc, 0, sizeof(*enc));
}

bool voice_speex_init(void) {
  bool ok;

  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  ok = prv_init_locked(&s_encoder, MIC_MANAGER_CHANNELS);
  if (ok) {
    s_users++;
  }
  pbl_mutex_unlock(&s_lock);

  return ok;
}

void voice_speex_deinit(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  PBL_ASSERTN(s_users > 0U);
  if (--s_users == 0U) {
    prv_deinit_locked(&s_encoder);
  }
  pbl_mutex_unlock(&s_lock);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
bool voice_speex_second_init(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  if (!s_second_encoder.initialized) {
    // The encoder's own allocations stop the system when they fail, so look before asking
    unsigned int used = 0;
    unsigned int free = 0;
    unsigned int max_free = 0;
    pbl_heap_stats(pbl_malloc_heap(), &used, &free, &max_free);
    if (free < SECOND_ENCODER_MIN_FREE_BYTES || max_free < SECOND_ENCODER_MIN_BLOCK_BYTES) {
      PBL_LOG_WRN("No memory for a second encoder (free %u B, largest %u B)", free, max_free);
    } else {
      (void)prv_init_locked(&s_second_encoder, 1);
    }
  }
  const bool ok = s_second_encoder.initialized;
  pbl_mutex_unlock(&s_lock);

  return ok;
}

void voice_speex_second_deinit(void) {
  pbl_mutex_lock(&s_lock, PBL_FOREVER);
  prv_deinit_locked(&s_second_encoder);
  pbl_mutex_unlock(&s_lock);
}
#endif

void voice_speex_get_transfer_info(AudioTransferInfoSpeex *info) {
  PBL_ASSERTN(s_encoder.initialized);
  PBL_ASSERTN(info);

  memset(info, 0, sizeof(AudioTransferInfoSpeex));
  strncpy(info->version, "1.2.1", sizeof(info->version) - 1);
  info->sample_rate = s_encoder.sample_rate;
  info->bit_rate = s_encoder.bit_rate;
  info->frame_size = (uint16_t)s_encoder.frame_size; // Explicit cast to uint16_t
  info->bitstream_version = s_encoder.bitstream_version;

  PBL_LOG_DBG("Transfer info: sample_rate=%" PRIu32 ", bit_rate=%" PRIu16 ", frame_size=%" PRIu16
              ", bitstream_version=%" PRIu8,
              info->sample_rate, info->bit_rate, info->frame_size, info->bitstream_version);

  // Additional validation
  if (info->sample_rate != 16000) {
    PBL_LOG_WRN("Unexpected sample rate in transfer info: %" PRIu32, info->sample_rate);
  }
}

int voice_speex_get_frame_size(void) {
  // Return total samples per frame (frame_size * channels for stereo)
  return s_encoder.initialized ? (int)(s_encoder.frame_size * s_encoder.channels) : 0;
}

int16_t *voice_speex_get_frame_buffer(void) {
  return s_encoder.initialized ? (int16_t *)s_encoder.frame_buffer : nullptr;
}

static int prv_encode_frame(VoiceSpeexEncoder *enc, int16_t *samples, uint8_t *encoded_data,
                            size_t max_encoded_size) {
  if (!enc->initialized) {
    PBL_LOG_ERR("encode_frame called but Speex not initialized");
    return -1;
  }

  if (!samples || !encoded_data) {
    PBL_LOG_ERR("encode_frame called with invalid buffers");
    return -1;
  }

  uint32_t total_samples = enc->frame_size * enc->channels;

  // Apply gain boost to samples
  for (uint32_t i = 0; i < total_samples; i++) {
    int32_t boosted = (int32_t)samples[i] * SPEEX_AUDIO_GAIN;
    // Clamp to int16_t range to prevent overflow
    if (boosted > INT16_MAX) {
      boosted = INT16_MAX;
    } else if (boosted < INT16_MIN) {
      boosted = INT16_MIN;
    }
    samples[i] = (int16_t)boosted;
  }

  // Reset bits structure
  speex_bits_reset(&enc->bits);

  if (enc->channels == 2) {
    // For stereo: encode stereo info and convert to mono in-place
    speex_encode_stereo_int(samples, enc->frame_size, &enc->bits);
  }

  // Encode frame (for stereo, samples have been converted to mono in-place by
  // speex_encode_stereo_int)
  speex_encode_int(enc->enc_state, (spx_int16_t *)samples, &enc->bits);

  // Write encoded data to buffer
  int encoded_bytes = speex_bits_write(&enc->bits, (char *)encoded_data, max_encoded_size);

  if (encoded_bytes < 0) {
    PBL_LOG_ERR("Failed to write Speex encoded data (returned %d)", encoded_bytes);
    return -1;
  }

  PBL_LOG_VERBOSE("Encoded frame: input_samples=%" PRIu32 ", output_bytes=%d, frame_size=%" PRIu32
                  ", channels=%" PRIu8,
                  total_samples, encoded_bytes, enc->frame_size, enc->channels);

  return encoded_bytes;
}

int voice_speex_encode_frame(int16_t *samples, uint8_t *encoded_data, size_t max_encoded_size) {
  return prv_encode_frame(&s_encoder, samples, encoded_data, max_encoded_size);
}

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
int voice_speex_second_encode_frame(int16_t *samples, uint8_t *encoded_data,
                                    size_t max_encoded_size) {
  return prv_encode_frame(&s_second_encoder, samples, encoded_data, max_encoded_size);
}
#endif

bool voice_speex_is_initialized(void) {
  return s_encoder.initialized;
}
