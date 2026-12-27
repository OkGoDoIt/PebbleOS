/* SPDX-FileCopyrightText: 2025 Joshua Jun */
/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <pebble/services/voice_endpoint.h>

/**
 * @defgroup services_voice_voice_speex Speex encoder
 * @ingroup services_voice
 * @brief Speex wideband (16 kHz) encoder used to stream dictation audio.
 *
 * The encoder owns the microphone frame buffer. Samples are boosted by a fixed gain before
 * encoding; stereo input is downmixed to mono with Speex stereo side information.
 * @{
 */

/** Bit rate of the encoded audio, in bits per second. */
#ifdef CONFIG_VOICE_SPEEX_HIGH_RATE
#define VOICE_SPEEX_BIT_RATE 16800
#else
#define VOICE_SPEEX_BIT_RATE 9800
#endif

/**
 * @brief Take a reference to the encoder, initializing it and allocating its buffers first.
 *
 * Each successful call must be balanced by voice_speex_deinit().
 *
 * @return true on success.
 */
bool voice_speex_init(void);

/**
 * @brief Release a reference to the encoder.
 *
 * The last one frees the encoder and its buffers. The microphone must be stopped first, as it
 * writes into the frame buffer.
 */
void voice_speex_deinit(void);

/**
 * @brief Get the transfer info sent to the phone before the encoded audio.
 *
 * The encoder must be initialized.
 *
 * @param[out] info Transfer info.
 */
void voice_speex_get_transfer_info(AudioTransferInfoSpeex *info);

/**
 * @brief Get the frame size.
 *
 * @return Samples per frame across all channels, or 0 if not initialized.
 */
int voice_speex_get_frame_size(void);

/**
 * @brief Get the buffer the microphone fills with one frame.
 *
 * @return Frame buffer, or NULL if not initialized.
 */
int16_t *voice_speex_get_frame_buffer(void);

/**
 * @brief Encode one frame.
 *
 * @param[in,out] samples voice_speex_get_frame_size() samples, modified in place (gain and
 * downmix).
 * @param[out] encoded_data Encoded output.
 * @param max_encoded_size Size of @p encoded_data in bytes.
 * @return Number of encoded bytes, or -1 on error.
 */
int voice_speex_encode_frame(int16_t *samples, uint8_t *encoded_data, size_t max_encoded_size);

#ifdef CONFIG_SERVICE_AUDIO_COMPANION_SECOND_MIC
/**
 * @brief Make a second encoder with the same settings, for a second microphone.
 *
 * It has one user, no reference count, and no frame buffer of its own to capture into. It takes
 * memory only while enough stays free for the rest of the watch.
 *
 * @return true if it can be used, also when it already existed.
 */
bool voice_speex_second_init(void);

/** @brief Free the second encoder, if there is one. */
void voice_speex_second_deinit(void);

/**
 * @brief Encode one mono frame with the second encoder. See voice_speex_encode_frame().
 *
 * @param[in,out] samples voice_speex_get_frame_size() samples, modified in place.
 * @param[out] encoded_data Encoded output.
 * @param max_encoded_size Size of @p encoded_data in bytes.
 * @return Number of encoded bytes, or -1 on error.
 */
int voice_speex_second_encode_frame(int16_t *samples, uint8_t *encoded_data,
                                    size_t max_encoded_size);
#endif

/**
 * @brief Check whether the encoder is initialized.
 *
 * @return true if initialized.
 */
bool voice_speex_is_initialized(void);

/** @} */
