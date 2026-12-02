// Copyright 2024-2025 Beken
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.


#ifndef __AUDIO_RECORD_H__
#define __AUDIO_RECORD_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <components/bk_audio/audio_streams/onboard_mic_stream_v2.h>
#include <components/bk_audio/audio_algorithms/aec_v3_algorithm_v2.h>
#include <components/bk_audio/audio_algorithms/eq_algorithm.h>
#include <components/bk_audio/audio_pipeline/rb_port.h>

typedef enum
{
    AUDIO_RECORD_UNKNOWN = 0,

    //AUDIO_RECORD_DEVICE,
    //AUDIO_RECORD_FILE,
    AUDIO_RECORD_ONBOARD_MIC,
    //AUDIO_RECORD_NET,
} audio_record_type_t;

typedef enum
{
    AUDIO_RECORD_ENCODER_PCM = 0, /*!< raw PCM, no encoder */
    AUDIO_RECORD_ENCODER_SBC,     /*!< mSBC, used by HFP */
    AUDIO_RECORD_ENCODER_G711A,   /*!< G.711 A-law */
    AUDIO_RECORD_ENCODER_G711U,   /*!< G.711 U-law */
    AUDIO_RECORD_ENCODER_G722,    /*!< G.722 */
    AUDIO_RECORD_ENCODER_OPUS,    /*!< Opus */
} audio_record_encoder_t;

typedef enum {
	AUDIO_MIC_MODE_DIFFEN = 0,
	AUDIO_MIC_MODE_SIGNAL_END,
	AUDIO_MIC_MODE_MAX,
} audio_mic_mode_t;

typedef enum
{
    AUDIO_RECORD_STA_IDLE = 0,
    AUDIO_RECORD_STA_RUNNING,
    AUDIO_RECORD_STA_PAUSED,
} audio_record_sta_t;

typedef enum
{
    AUDIO_RECORD_PAUSE,
    AUDIO_RECORD_RESUME,
    AUDIO_RECORD_SET_ADC_GAIN,
} audio_record_ctl_t;

typedef enum
{
    AUDIO_RECORD_AEC_DISABLE = 0,     /*!< no AEC, default */
    AUDIO_RECORD_AEC_HW_LOOP,         /*!< internal loop: mic ADC appends a ref lane (adc_cfg.aec_en=1) */
    AUDIO_RECORD_AEC_SW_REF,          /*!< software reference from ref_port */
    AUDIO_RECORD_AEC_HW_IN_CHANNEL,   /*!< one real ADC channel carries the reference */
} audio_record_aec_mode_t;

/* AEC is fixed at open time; when enabled, read_data() returns processed audio.
 * Only 8000/16000 Hz are supported. Mic path follows the lane count
 * (dual_ch = lanes - 1, up to 3 mics); output is mono. */
typedef struct
{
    audio_record_aec_mode_t mode;      /*!< decided at open time */
    /* fs/multi_in_port_num/aec_loop are overwritten by open.
     * HW_IN_CHANNEL: cfg.ref_ch selects the ref ADC channel (AEC_REF_CH_DEFAULT = ADC ch0),
     * that channel must be in ch_bitmap and the rest are mics. */
    aec_v3_algorithm_cfg_t  cfg;
    audio_port_handle_t     ref_port;  /*!< SW_REF only, owned by caller, must outlive the record */
} audio_record_aec_cfg_t;

/*
 * Mic port config.
 * Analog: ch_bitmap selects ADC channels, chl_cfg[j] configures channel j;
 *   chl_cfg[j].bits == 0 falls back to bitsPerSample/adc_gain/mic_mode.
 * DMIC: dmic_en != 0 uses dmic_cfg; ch_bitmap must match the dmic mode
 *   (MODE_0 = one mic on ch0, MODE_1 = two mics on ch1|ch2).
 */
typedef struct
{
    uint8_t              dmic_en;                  /*!< 0: analog, non-zero: dmic */
    aud_dmic_config_t    dmic_cfg;                 /*!< only when dmic_en is set */
    aud_adc_chl_config_t chl_cfg[AUD_ADC_CHL_MAX]; /*!< analog per-channel cfg */

    /* Zero means "inherit the legacy field in audio_record_cfg_t". */
    uint32_t             ch_bitmap;                /*!< 0: use cfg->ch_bitmap */
    float                adc_gain;                 /*!< 0: use cfg->adc_gain; chl_cfg dig_gain wins */
    audio_mic_mode_t     mic_mode;                 /*!< DIFFEN: use cfg->mic_mode */
    uint32_t             multi_out_port_num;       /*!< extra multi-output slots, 0: none */
} audio_record_mic_cfg_t;

typedef struct
{
    uint8_t port;
    uint8_t nChans;            /*!< output channels: mic lanes, minus the ref ADC channel in
                                    HW_IN_CHANNEL mode; 1 when AEC is enabled */
    uint32_t sampRate;
    uint8_t bitsPerSample;
    float adc_gain;            /*!< legacy mic digital gain (dB); mic.adc_gain wins when non-zero */
    audio_mic_mode_t mic_mode; /*!< legacy; mic.mic_mode wins unless DIFFEN */
    uint32_t frame_size;
    uint32_t pool_size;
    audio_record_encoder_t encoder_type; /*!< non-PCM: read_data() returns encoded data, read in whole-frame
                                              multiples (G711/G722: frame_size/2) to avoid extra latency */
    uint32_t ch_bitmap;                  /*!< legacy; mic.ch_bitmap wins when non-zero */
    audio_record_mic_cfg_t mic;          /*!< mic port config */
    uint8_t eq_enable;                   /*!< non-zero: insert EQ after mic */
    eq_algorithm_cfg_t eq_cfg;           /*!< only used when eq_enable is set */
    audio_record_aec_cfg_t aec;          /*!< all zero: AEC disabled */
} audio_record_cfg_t;

#define DEFAULT_AUDIO_RECORD_CONFIG() {              \
    .port = 0,                                       \
    .nChans = 1,                                     \
    .sampRate = 8000,                                \
    .bitsPerSample = 16,                             \
    .adc_gain = 16.0f,                               \
    .mic_mode = AUDIO_MIC_MODE_DIFFEN,               \
    .frame_size = 320,                               \
    .pool_size  = 640,                               \
    .encoder_type = AUDIO_RECORD_ENCODER_PCM,        \
    .ch_bitmap    = ONBOARD_MIC_ADC_ACTIVE_CH_0_BIT, \
    .eq_enable    = 0,                               \
    .aec = {                                         \
        .mode = AUDIO_RECORD_AEC_DISABLE,            \
        .cfg  = DEFAULT_AEC_V3_ALGORITHM_CONFIG(),   \
    },                                               \
}

typedef struct audio_record audio_record_t;

typedef struct
{
    int (*open)(audio_record_t *record, audio_record_cfg_t *config);
    int (*read)(audio_record_t *record, char *buffer, uint32_t len);
    int (*control)(audio_record_t *record, audio_record_ctl_t ctl);
    int (*close)(audio_record_t *record);
} audio_record_ops_t;

struct audio_record
{
    audio_record_ops_t *ops;

    audio_record_cfg_t config;

    void *record_ctx;
};

/**
 * @brief  Create a record handle. Call before other APIs.
 * @param  record_type  record type
 * @param  config       config used by audio_record_open()
 * @return handle, or NULL on failure
 */
audio_record_t *audio_record_create(  audio_record_type_t record_type, audio_record_cfg_t *config);

/**
 * @brief  Destroy a record handle.
 * @param  record  record handle
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_destroy(audio_record_t *record);

/**
 * @brief  Open the record and start capturing.
 * @param  record  record handle
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_open(audio_record_t *record);

/**
 * @brief  Stop capturing and close the record.
 * @param  record  record handle
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_close(audio_record_t *record);

/**
 * @brief  Read mic data, blocks until len bytes are available.
 * @param  record  record handle
 * @param  buffer  output buffer
 * @param  len     bytes to read
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_read_data(audio_record_t *record, char *buffer, uint32_t len);

/**
 * @brief  Control the record (pause / resume / set ADC gain).
 * @param  record  record handle
 * @param  ctl     control opcode
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_control(audio_record_t *record, audio_record_ctl_t ctl);

/**
 * @brief  Set the ADC gain and apply it immediately.
 * @param  record  record handle
 * @param  value   gain in dB
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_set_adc_gain(audio_record_t *record, float value);

/**
 * @brief  Set one ADC channel's digital gain and apply it immediately.
 *         Analog mic only; DMIC and the HW in-channel reference are rejected.
 * @param  record  record handle (must be opened)
 * @param  ch      ADC channel
 * @param  value   gain in dB
 * @return BK_OK on success, otherwise failure
 */
bk_err_t audio_record_set_chl_gain(audio_record_t *record, aud_adc_chl_t ch, float value);

/**
 * @brief  Get the EQ element; NULL when EQ is disabled.
 */
void *audio_record_get_eq(audio_record_t *record);

/**
 * @brief  Get the AEC element; NULL when AEC is disabled.
 */
void *audio_record_get_aec(audio_record_t *record);

/**
 * @brief  Get the mic element. It has one multi-output slot:
 *         audio_element_set_multi_output_port(audio_record_get_mic(record), port, 0).
 */
void *audio_record_get_mic(audio_record_t *record);

#ifdef __cplusplus
}
#endif
#endif /* __AUDIO_RECORD_H__ */
