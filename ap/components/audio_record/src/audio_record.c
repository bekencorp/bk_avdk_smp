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

#include <common/bk_include.h>
#include <os/os.h>
#include <os/mem.h>
#include <modules/pm.h>
#include <components/bk_audio/audio_pipeline/audio_pipeline.h>
#include <components/bk_audio/audio_pipeline/audio_event_iface.h>
#include <components/bk_audio/audio_utils/audio_pm_util.h>
#include <components/bk_audio/audio_streams/raw_stream.h>
#include <components/bk_audio/audio_streams/onboard_mic_stream_v2.h>
#include <components/bk_audio/audio_encoders/sbc_enc.h>
#include <components/bk_audio/audio_encoders/g711_encoder.h>
#include <components/bk_audio/audio_encoders/g722_encoder.h>
#include <components/bk_audio/audio_encoders/opus_enc.h>
#include <modules/bk_g722.h>

#if CONFIG_ADK_EQ_ALGORITHM
#include <components/bk_audio/audio_algorithms/eq_algorithm.h>
#endif

#if CONFIG_ADK_DEBUG_DUMP_UTIL
#include <components/bk_audio/audio_utils/debug_dump_util.h>
#endif

#include "audio_record.h"

#define AUDIO_RECORD_TAG                 "aud_rec"
#define AUDIO_RECORD_LISTENER_TASK_PRI   (4)
#define AUDIO_RECORD_LISTENER_TASK_STACK (2048)

typedef struct {
    audio_pipeline_handle_t pipeline;
    audio_element_handle_t mic;
#if CONFIG_ADK_AEC_V3_ALGORITHM
    audio_element_handle_t aec;
#endif
#if CONFIG_ADK_EQ_ALGORITHM
    audio_element_handle_t eq;
#endif
    audio_element_handle_t encoder;
    audio_element_handle_t raw_stream;
    audio_event_iface_handle_t listener_evt;
    beken_thread_t listener_thread;
    volatile bool listener_running;
    audio_record_sta_t state;
} audio_record_ctx_t;

static audio_element_handle_t audio_record_create_encoder(const audio_record_cfg_t *cfg)
{
    switch (cfg->encoder_type) {
        case AUDIO_RECORD_ENCODER_PCM:
            return NULL;

        case AUDIO_RECORD_ENCODER_SBC:
#if CONFIG_ADK_SBC_ENCODER
            {
                sbc_encoder_cfg_t enc_cfg = DEFAULT_SBC_ENCODER_CONFIG();
                enc_cfg.sample_rate = cfg->sampRate;
                enc_cfg.channels    = cfg->nChans;
                enc_cfg.msbc_mode   = true;
                return sbc_enc_init(&enc_cfg);
            }
#else
            return NULL;
#endif

        case AUDIO_RECORD_ENCODER_G711A:
        case AUDIO_RECORD_ENCODER_G711U:
#if CONFIG_ADK_G711_ENCODER
            {
                g711_encoder_cfg_t enc_cfg = DEFAULT_G711_ENCODER_CONFIG();
                enc_cfg.buf_sz         = cfg->frame_size;
                enc_cfg.out_block_size = cfg->frame_size / 2;
                enc_cfg.enc_mode       = (cfg->encoder_type == AUDIO_RECORD_ENCODER_G711U) ?
                                         G711_ENC_MODE_U_LOW : G711_ENC_MODE_A_LOW;
                return g711_encoder_init(&enc_cfg);
            }
#else
            return NULL;
#endif

        case AUDIO_RECORD_ENCODER_G722:
#if CONFIG_ADK_G722_ENCODER
            {
                g722_encoder_cfg_t enc_cfg = DEFAULT_G722_ENCODER_CONFIG();
                enc_cfg.buf_sz         = cfg->frame_size;
                enc_cfg.out_block_size = cfg->frame_size / 2;
                enc_cfg.options        = (cfg->sampRate == 8000) ? G722_SAMPLE_RATE_8000 : 0;
                return g722_encoder_init(&enc_cfg);
            }
#else
            return NULL;
#endif

        case AUDIO_RECORD_ENCODER_OPUS:
#if CONFIG_ADK_OPUS_ENCODER
            {
                opus_enc_cfg_t enc_cfg = DEFAULT_OPUS_ENC_CONFIG();
                enc_cfg.buf_sz                     = cfg->frame_size;
                enc_cfg.sample_rate                = cfg->sampRate;
                enc_cfg.channels                   = cfg->nChans;
                enc_cfg.frame_samples_per_channel  = cfg->frame_size / (2 * cfg->nChans);
                return opus_enc_init(&enc_cfg);
            }
#else
            return NULL;
#endif

        default:
            return NULL;
    }
}

/* Number of mic lanes delivered to the pipeline, i.e. ch_bitmap minus an
 * in-channel reference lane. This is the AEC input mic count (1 = single,
 * 2 = dual, 3 = triple mic), not the record output channel count. */
static uint32_t audio_record_mic_lane_num(const audio_record_cfg_t *cfg)
{
    uint32_t lanes = 0;

    for (uint32_t j = 0; j < AUD_ADC_CHL_MAX; j++) {
        if (cfg->ch_bitmap & (1U << j)) {
            lanes++;
        }
    }
    if (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL && lanes > 0) {
        lanes--;
    }
    return lanes;
}

/* Output channels of the record element. AEC always emits one mono channel,
 * even when it consumes multiple mics; without AEC every mic lane passes through. */
static uint32_t audio_record_out_ch_num(const audio_record_cfg_t *cfg)
{
    return (cfg->aec.mode == AUDIO_RECORD_AEC_DISABLE) ?
           audio_record_mic_lane_num(cfg) : 1;
}

/* ADC channel that carries the loopback reference in HW_IN_CHANNEL mode. */
static uint8_t audio_record_aec_ref_ch(const audio_record_cfg_t *cfg)
{
    return (cfg->aec.cfg.aec_cfg.ref_ch == AEC_REF_CH_DEFAULT) ?
           AUD_ADC_CHL_0 : cfg->aec.cfg.aec_cfg.ref_ch;
}

static bool audio_record_mic_cfg_valid(const audio_record_cfg_t *cfg)
{
    if (cfg->ch_bitmap == 0 || (cfg->ch_bitmap & ~((1U << AUD_ADC_CHL_MAX) - 1U))) {
        return false;
    }
    if (cfg->mic.dmic_en) {
        /* MODE_0 = one digital mic on ch0, MODE_1 = two digital mics on ch1|ch2.
         * An in-channel reference, if any, rides its own ADC channel. */
        uint32_t dmic_mask = (cfg->mic.dmic_cfg.dmic_mode == AUD_DMIC_MODE_0) ? 0x1U : 0x6U;
        uint32_t allowed = dmic_mask;

        if (cfg->mic.dmic_cfg.dmic_mode >= AUD_DMIC_MODE_MAX) {
            return false;
        }
        if (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL) {
            allowed |= (1U << audio_record_aec_ref_ch(cfg));
        }
        if ((cfg->ch_bitmap & dmic_mask) != dmic_mask || (cfg->ch_bitmap & ~allowed)) {
            return false;
        }
    }
    if (cfg->nChans != audio_record_out_ch_num(cfg)) {
        return false;
    }
    return true;
}

static bool audio_record_aec_cfg_valid(const audio_record_cfg_t *cfg)
{
    if (cfg->aec.mode == AUDIO_RECORD_AEC_DISABLE) {
        return true;
    }
#if !CONFIG_ADK_AEC_V3_ALGORITHM
    return false;
#else
    if (cfg->aec.mode != AUDIO_RECORD_AEC_HW_LOOP &&
        cfg->aec.mode != AUDIO_RECORD_AEC_SW_REF &&
        cfg->aec.mode != AUDIO_RECORD_AEC_HW_IN_CHANNEL) {
        return false;
    }
    if (cfg->sampRate != 8000 && cfg->sampRate != 16000) {
        return false;
    }
    if (cfg->nChans != 1) {
        return false;
    }

    /* dual_ch encodes mic-count - 1: 0 = single, 1 = dual, 2 = triple mic.
     * AEC v2 supports up to three mic lanes. */
    if (audio_record_mic_lane_num(cfg) == 0 || audio_record_mic_lane_num(cfg) > 3) {
        return false;
    }
    if (cfg->aec.mode == AUDIO_RECORD_AEC_SW_REF && !cfg->aec.ref_port) {
        return false;
    }
    if (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL) {
        uint8_t ref_ch = audio_record_aec_ref_ch(cfg);

        /* The reference rides a real ADC channel, so it must be in ch_bitmap and
         * at least one other channel is needed for the mic. */
        if (ref_ch >= AUD_ADC_CHL_MAX || !(cfg->ch_bitmap & (1U << ref_ch))) {
            return false;
        }
    }
    return true;
#endif
}

#if CONFIG_ADK_AEC_V3_ALGORITHM
static audio_element_handle_t audio_record_create_aec(const audio_record_cfg_t *cfg)
{
    if (cfg->aec.mode == AUDIO_RECORD_AEC_DISABLE) {
        return NULL;
    }

    aec_v3_algorithm_cfg_t aec_cfg = cfg->aec.cfg;
    aec_cfg.aec_cfg.mode = (cfg->aec.mode == AUDIO_RECORD_AEC_SW_REF) ? AEC_MODE_SOFTWARE : AEC_MODE_HARDWARE;
    aec_cfg.aec_cfg.aec_loop = (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL) ?
                               AEC_HW_REF_IN_CHANNEL : AEC_HW_REF_APPEND;
    aec_cfg.aec_cfg.ref_ch = (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL) ?
                             audio_record_aec_ref_ch(cfg) : AEC_REF_CH_DEFAULT;
    aec_cfg.aec_cfg.fs   = cfg->sampRate;
    aec_cfg.aec_cfg.adc_ch_num = 0;
    for (uint32_t j = 0; j < AUD_ADC_CHL_MAX; j++) {
        if (cfg->ch_bitmap & (1U << j)) {
            aec_cfg.aec_cfg.adc_ch_num++;
        }
    }

    uint32_t mic_lanes     = audio_record_mic_lane_num(cfg);
    aec_cfg.dual_ch        = (mic_lanes > 0) ? (int)(mic_lanes - 1) : 0;
    aec_cfg.multi_in_port_num = (cfg->aec.mode == AUDIO_RECORD_AEC_SW_REF) ? 1 : 0;

    return aec_v3_algorithm_init(&aec_cfg);
}
#endif

static void audio_record_event_listener_task(void *arg)
{
    audio_record_ctx_t *ctx = (audio_record_ctx_t *)arg;
    audio_event_iface_msg_t msg = {0};

    while (ctx && ctx->listener_running) {
        (void)audio_event_iface_listen(ctx->listener_evt, &msg, 20 / portTICK_RATE_MS);
    }

    if (ctx) {
        ctx->listener_thread = NULL;
    }
    rtos_delete_thread(NULL);
}

static void audio_record_build_mic_cfg(const audio_record_cfg_t *cfg, audio_record_aec_mode_t aec_mode,
                                       onboard_mic_stream_cfg_t *mic_cfg)
{
    uint32_t ch_num = 0;

    mic_cfg->adc_cfg.sample_rate   = cfg->sampRate;
    mic_cfg->adc_cfg.adc_samp_edge = AUD_ADC_SAMP_EDGE_RISING;
    mic_cfg->adc_cfg.clk_src = AUD_CLK_APLL;
    mic_cfg->adc_cfg.aec_en  = (aec_mode == AUDIO_RECORD_AEC_HW_LOOP) ? 1 : 0;
    mic_cfg->hw_ref_ch       = (aec_mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL) ?
                               audio_record_aec_ref_ch(cfg) : ONBOARD_MIC_HW_REF_CH_NONE;
    mic_cfg->dmic_en         = cfg->mic.dmic_en ? 1 : 0;
    if (mic_cfg->dmic_en) {
        mic_cfg->dmic_cfg = cfg->mic.dmic_cfg;
    }

    mic_cfg->ch_bitmap = cfg->ch_bitmap;
    for (uint32_t j = 0; j < AUD_ADC_CHL_MAX; j++) {
        if (!(cfg->ch_bitmap & (1U << j))) {
            continue;
        }
        ch_num++;
        if (mic_cfg->dmic_en) {
            /* dmic ignores the analog per-channel cfg */
            continue;
        }
        if (cfg->mic.chl_cfg[j].bits) {
            mic_cfg->adc_cfg.chl_cfg[j].bits     = cfg->mic.chl_cfg[j].bits;
            mic_cfg->adc_cfg.chl_cfg[j].dig_gain = cfg->mic.chl_cfg[j].dig_gain;
            mic_cfg->adc_cfg.chl_cfg[j].ana_gain = cfg->mic.chl_cfg[j].ana_gain;
        } else {
            mic_cfg->adc_cfg.chl_cfg[j].bits     = cfg->bitsPerSample;
            mic_cfg->adc_cfg.chl_cfg[j].dig_gain = cfg->adc_gain;
            mic_cfg->adc_cfg.chl_cfg[j].ana_gain = 20;
        }
        mic_cfg->adc_cfg.chl_cfg[j].adc_mode = (cfg->mic_mode == AUDIO_MIC_MODE_SIGNAL_END) ?
                                               AUD_ADC_MODE_SIGNAL_END : AUD_ADC_MODE_DIFFEN;
    }

    mic_cfg->adc_cfg.chl_num = (uint8_t)ch_num;
    mic_cfg->frame_size     = cfg->frame_size;
    mic_cfg->out_block_size = cfg->frame_size;
    mic_cfg->out_block_num = 2;
    mic_cfg->multi_out_port_num = (int)cfg->mic.multi_out_port_num;
}

static void audio_record_mic_cfg_resolve(audio_record_cfg_t *cfg)
{
    if (cfg->mic.ch_bitmap != 0) {
        cfg->ch_bitmap = cfg->mic.ch_bitmap;
    }
    if (cfg->mic.adc_gain != 0.0f) {
        cfg->adc_gain = cfg->mic.adc_gain;
    }
    if (cfg->mic.mic_mode != AUDIO_MIC_MODE_DIFFEN) {
        cfg->mic_mode = cfg->mic.mic_mode;
    }
}

audio_record_t *audio_record_create(audio_record_type_t record_type, audio_record_cfg_t *config)
{
    if (!config || record_type != AUDIO_RECORD_ONBOARD_MIC) {
        return NULL;
    }

    audio_record_t *record = os_malloc(sizeof(audio_record_t));
    if (!record) {
        return NULL;
    }
    os_memset(record, 0, sizeof(audio_record_t));
    os_memcpy(&record->config, config, sizeof(audio_record_cfg_t));
    return record;
}

bk_err_t audio_record_open(audio_record_t *record)
{
    if (!record) {
        BK_LOGD(AUDIO_RECORD_TAG, "%s, %d, record is NULL.\n", __func__, __LINE__);
        return BK_FAIL;
    }

    if (record->record_ctx) {
        BK_LOGD(AUDIO_RECORD_TAG, "%s, %d, audio_record_open already opened.\n", __func__, __LINE__);
        return BK_OK;
    }

    audio_record_mic_cfg_resolve(&record->config);

    if (!audio_record_mic_cfg_valid(&record->config)) {
        BK_LOGE(AUDIO_RECORD_TAG, "%s, invalid mic cfg: ch_bitmap:0x%x nChans:%d dmic:%d mode:%d ref_ch:%d\n",
                __func__, record->config.ch_bitmap, record->config.nChans, record->config.mic.dmic_en,
                record->config.mic.dmic_cfg.dmic_mode, record->config.aec.cfg.aec_cfg.ref_ch);
        return BK_FAIL;
    }

    if (!audio_record_aec_cfg_valid(&record->config)) {
        BK_LOGE(AUDIO_RECORD_TAG, "%s, invalid aec cfg: mode:%d rate:%d ch:%d frame:%d ref_port:%p\n",
                __func__, record->config.aec.mode, record->config.sampRate, record->config.nChans,
                record->config.frame_size, record->config.aec.ref_port);
        return BK_FAIL;
    }

    bk_audio_pm_vote_cpu_freq_acquire();

    audio_record_ctx_t *ctx = os_malloc(sizeof(audio_record_ctx_t));
    if (!ctx) {
        bk_audio_pm_vote_cpu_freq_release();
        return BK_FAIL;
    }
    os_memset(ctx, 0x00, sizeof(audio_record_ctx_t));

    audio_pipeline_cfg_t pipeline_cfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
    ctx->pipeline = audio_pipeline_init(&pipeline_cfg);
    if (!ctx->pipeline) {
        goto fail;
    }

    onboard_mic_stream_cfg_t mic_cfg = DEFAULT_ONBOARD_MIC_ADC_STREAM_CONFIG();
    audio_record_build_mic_cfg(&record->config, record->config.aec.mode, &mic_cfg);
    BK_LOGI(AUDIO_RECORD_TAG, "mic cfg: rate=%d, ch_num=%d, bits0=%d, frame=%d, ch_bitmap=0x%x\n",
            mic_cfg.adc_cfg.sample_rate, mic_cfg.adc_cfg.chl_num, mic_cfg.adc_cfg.chl_cfg[0].bits,
            mic_cfg.frame_size, mic_cfg.ch_bitmap);

    ctx->mic = onboard_mic_stream_init(&mic_cfg);
    if (!ctx->mic) {
        BK_LOGE(AUDIO_RECORD_TAG, "onboard_mic_stream_init failed");
        goto fail;
    }

    raw_stream_cfg_t raw_cfg = {
        .type = AUDIO_STREAM_READER,
        .out_block_size = record->config.frame_size,
        .out_block_num = 4,
        .output_port_type = PORT_TYPE_FB,
    };
    ctx->raw_stream = raw_stream_init(&raw_cfg);
    if (!ctx->raw_stream) {
        goto fail;
    }

    ctx->encoder = audio_record_create_encoder(&record->config);
    if (record->config.encoder_type != AUDIO_RECORD_ENCODER_PCM && !ctx->encoder) {
        BK_LOGE(AUDIO_RECORD_TAG, "%s, encoder init failed type:%d\n", __func__, record->config.encoder_type);
        goto fail;
    }

#if CONFIG_ADK_AEC_V3_ALGORITHM
    ctx->aec = audio_record_create_aec(&record->config);
    if (record->config.aec.mode != AUDIO_RECORD_AEC_DISABLE && !ctx->aec) {
        BK_LOGE(AUDIO_RECORD_TAG, "%s, aec init failed mode:%d\n", __func__, record->config.aec.mode);
        goto fail;
    }
#endif

#if CONFIG_ADK_EQ_ALGORITHM
    if (record->config.eq_enable) {
        ctx->eq = eq_algorithm_init(&record->config.eq_cfg);
        if (!ctx->eq) {
            BK_LOGE(AUDIO_RECORD_TAG, "%s, eq init failed\n", __func__);
            goto fail;
        }
    }
#endif
    /*
     * Avoid forever blocking in raw_stream_read().
     * HFP stop path waits thread exit by semaphore, so reader must wake up
     * periodically to observe hf_auido_start == 0 and break its loop.
     */
    //audio_element_set_input_timeout(ctx->raw_stream, 20 / portTICK_RATE_MS);

    if (BK_OK != audio_pipeline_register(ctx->pipeline, ctx->mic, "mic")) {
        goto fail;
    }
#if CONFIG_ADK_AEC_V3_ALGORITHM
    if (ctx->aec && BK_OK != audio_pipeline_register(ctx->pipeline, ctx->aec, "aec")) {
        goto fail;
    }
#endif
#if CONFIG_ADK_EQ_ALGORITHM
    if (ctx->eq && BK_OK != audio_pipeline_register(ctx->pipeline, ctx->eq, "eq")) {
        goto fail;
    }
#endif
    if (ctx->encoder && BK_OK != audio_pipeline_register(ctx->pipeline, ctx->encoder, "encoder")) {
        goto fail;
    }
    if (BK_OK != audio_pipeline_register(ctx->pipeline, ctx->raw_stream, "raw")) {
        goto fail;
    }
    {
        /* mic -> [aec] -> [eq] -> [encoder] -> raw */
        const char *link_tag[5];
        int link_num = 0;
        link_tag[link_num++] = "mic";
#if CONFIG_ADK_AEC_V3_ALGORITHM
        if (ctx->aec) {
            link_tag[link_num++] = "aec";
        }
#endif
#if CONFIG_ADK_EQ_ALGORITHM
        if (ctx->eq) {
            link_tag[link_num++] = "eq";
        }
#endif
        if (ctx->encoder) {
            link_tag[link_num++] = "encoder";
        }
        link_tag[link_num++] = "raw";
        if (BK_OK != audio_pipeline_link(ctx->pipeline, link_tag, link_num)) {
            goto fail;
        }
    }
    audio_event_iface_cfg_t evt_cfg = AUDIO_EVENT_IFACE_DEFAULT_CFG();
    ctx->listener_evt = audio_event_iface_init(&evt_cfg);
    if (!ctx->listener_evt) {
        goto fail;
    }
    if (BK_OK != audio_pipeline_set_listener(ctx->pipeline, ctx->listener_evt)) {
        goto fail;
    }
    ctx->listener_running = true;
    if (kNoErr != rtos_create_thread(&ctx->listener_thread,
                                     AUDIO_RECORD_LISTENER_TASK_PRI,
                                     "aud_rec_evt",
                                     (beken_thread_function_t)audio_record_event_listener_task,
                                     AUDIO_RECORD_LISTENER_TASK_STACK,
                                     ctx)) {
        ctx->listener_running = false;
        goto fail;
    }
#if CONFIG_ADK_AEC_V3_ALGORITHM
    if (ctx->aec && record->config.aec.mode == AUDIO_RECORD_AEC_SW_REF) {
        if (BK_OK != audio_element_set_multi_input_port(ctx->aec, record->config.aec.ref_port, 0)) {
            BK_LOGE(AUDIO_RECORD_TAG, "%s, set aec ref port failed\n", __func__);
            goto fail;
        }
    }
#endif
    if (BK_OK != audio_pipeline_run(ctx->pipeline)) {
        BK_LOGE(AUDIO_RECORD_TAG, "audio_pipeline_run failed\n");
        goto fail;
    }

    ctx->state = AUDIO_RECORD_STA_RUNNING;
    record->record_ctx = ctx;
    BK_LOGI(AUDIO_RECORD_TAG, "audio_record_open success, aec mode:%d\n", record->config.aec.mode);

#if CONFIG_ADK_DEBUG_DUMP_UTIL
    aud_dump_cli_init();
#endif

    return BK_OK;

fail:
    if (ctx) {
        if (ctx->listener_thread) {
            ctx->listener_running = false;
            while (ctx->listener_thread) {
                rtos_delay_milliseconds(5);
            }
        }
        if (ctx->pipeline && ctx->listener_evt) {
            audio_pipeline_remove_listener(ctx->pipeline);
        }
        if (ctx->listener_evt) {
            audio_event_iface_destroy(ctx->listener_evt);
        }
        if (ctx->pipeline) {
            audio_pipeline_deinit(ctx->pipeline);
        }
        if (ctx->mic) {
            audio_element_deinit(ctx->mic);
        }
#if CONFIG_ADK_AEC_V3_ALGORITHM
        if (ctx->aec) {
            audio_element_deinit(ctx->aec);
        }
#endif
#if CONFIG_ADK_EQ_ALGORITHM
        if (ctx->eq) {
            audio_element_deinit(ctx->eq);
        }
#endif
        if (ctx->encoder) {
            audio_element_deinit(ctx->encoder);
        }
        if (ctx->raw_stream) {
            audio_element_deinit(ctx->raw_stream);
        }
        os_free(ctx);
    }
    bk_audio_pm_vote_cpu_freq_release();
    return BK_FAIL;
}

bk_err_t audio_record_close(audio_record_t *record)
{
    if (!record) {
        return BK_FAIL;
    }

    audio_record_ctx_t *ctx = (audio_record_ctx_t *)record->record_ctx;
    if (!ctx) {
        return BK_OK;
    }

    if (ctx->pipeline) {
        audio_pipeline_stop(ctx->pipeline);
        audio_pipeline_wait_for_stop(ctx->pipeline);
        audio_pipeline_terminate(ctx->pipeline);
    }
    if (ctx->listener_thread) {
        ctx->listener_running = false;
        while (ctx->listener_thread) {
            rtos_delay_milliseconds(5);
        }
    }
    if (ctx->pipeline && ctx->listener_evt) {
        audio_pipeline_remove_listener(ctx->pipeline);
    }
    if (ctx->listener_evt) {
        audio_event_iface_destroy(ctx->listener_evt);
    }

    if (ctx->pipeline && ctx->raw_stream) {
        audio_pipeline_unregister(ctx->pipeline, ctx->raw_stream);
    }
    if (ctx->pipeline && ctx->encoder) {
        audio_pipeline_unregister(ctx->pipeline, ctx->encoder);
    }
#if CONFIG_ADK_EQ_ALGORITHM
    if (ctx->pipeline && ctx->eq) {
        audio_pipeline_unregister(ctx->pipeline, ctx->eq);
    }
#endif
#if CONFIG_ADK_AEC_V3_ALGORITHM
    if (ctx->pipeline && ctx->aec) {
        audio_pipeline_unregister(ctx->pipeline, ctx->aec);
    }
#endif
    if (ctx->pipeline && ctx->mic) {
        audio_pipeline_unregister(ctx->pipeline, ctx->mic);
    }

    if (ctx->raw_stream) {
        audio_element_deinit(ctx->raw_stream);
    }
    if (ctx->mic) {
        audio_element_deinit(ctx->mic);
    }
#if CONFIG_ADK_AEC_V3_ALGORITHM
    if (ctx->aec) {
        audio_element_deinit(ctx->aec);
    }
#endif
#if CONFIG_ADK_EQ_ALGORITHM
    if (ctx->eq) {
        audio_element_deinit(ctx->eq);
    }
#endif
    if (ctx->encoder) {
        audio_element_deinit(ctx->encoder);
    }
    if (ctx->pipeline) {
        audio_pipeline_deinit(ctx->pipeline);
    }

    os_free(ctx);
    record->record_ctx = NULL;
    bk_audio_pm_vote_cpu_freq_release();
    return BK_OK;
}

bk_err_t audio_record_destroy(audio_record_t *record)
{
    if (!record) {
        return BK_OK;
    }

    audio_record_close(record);
    os_free(record);
    return BK_OK;
}

bk_err_t audio_record_read_data(audio_record_t *record, char *buffer, uint32_t len)
{
    if (!record || !buffer || !len) {
        return BK_FAIL;
    }

    audio_record_ctx_t *ctx = (audio_record_ctx_t *)record->record_ctx;
    if (!ctx || !ctx->raw_stream) {
        return BK_FAIL;
    }

    return raw_stream_read(ctx->raw_stream, buffer, len);
}

bk_err_t audio_record_control(audio_record_t *record, audio_record_ctl_t ctl)
{
    if (!record) {
        return BK_FAIL;
    }

    audio_record_ctx_t *ctx = (audio_record_ctx_t *)record->record_ctx;
    if (!ctx) {
        return BK_FAIL;
    }

    switch (ctl) {
        case AUDIO_RECORD_PAUSE:
            return audio_pipeline_pause(ctx->pipeline);
        case AUDIO_RECORD_RESUME:
            return audio_pipeline_resume(ctx->pipeline);
        case AUDIO_RECORD_SET_ADC_GAIN: {
            bk_err_t ret = BK_OK;

            /* Apply to every mic lane; the in-channel reference lane is not a mic. */
            for (uint32_t j = 0; j < AUD_ADC_CHL_MAX; j++) {
                if (!(record->config.ch_bitmap & (1U << j))) {
                    continue;
                }
                if (record->config.aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL &&
                    j == audio_record_aec_ref_ch(&record->config)) {
                    continue;
                }
                ret = onboard_mic_stream_set_digital_gain(ctx->mic, record->config.adc_gain,
                                                          (aud_adc_chl_t)j);
                if (ret != BK_OK) {
                    break;
                }
            }
            return ret;
        }
        default:
            return BK_OK;
    }
}

bk_err_t audio_record_set_adc_gain(audio_record_t *record, float value)
{
    if (!record) {
        return BK_FAIL;
    }

    record->config.adc_gain = value;
    return audio_record_control(record, AUDIO_RECORD_SET_ADC_GAIN);
}

bk_err_t audio_record_set_chl_gain(audio_record_t *record, aud_adc_chl_t ch, float value)
{
    if (!record || (uint32_t)ch >= AUD_ADC_CHL_MAX) {
        return BK_FAIL;
    }

    audio_record_cfg_t *cfg = &record->config;

    /* digital gain only applies to analog ADC channels */
    if (cfg->mic.dmic_en || !(cfg->ch_bitmap & (1U << ch))) {
        return BK_FAIL;
    }
    if (cfg->aec.mode == AUDIO_RECORD_AEC_HW_IN_CHANNEL &&
        (uint32_t)ch == audio_record_aec_ref_ch(cfg)) {
        return BK_FAIL;
    }

    audio_record_ctx_t *ctx = (audio_record_ctx_t *)record->record_ctx;
    if (!ctx) {
        return BK_FAIL;
    }

    bk_err_t ret = onboard_mic_stream_set_digital_gain(ctx->mic, value, ch);
    if (ret != BK_OK) {
        return ret;
    }

    /* keep the per-channel cfg in sync, otherwise a re-open falls back to the global gain */
    if (cfg->mic.chl_cfg[ch].bits == 0) {
        cfg->mic.chl_cfg[ch].bits     = cfg->bitsPerSample;
        cfg->mic.chl_cfg[ch].ana_gain = 20;   /* same default as the builder */
    }
    cfg->mic.chl_cfg[ch].dig_gain = value;
    return BK_OK;
}

void *audio_record_get_eq(audio_record_t *record)
{
#if CONFIG_ADK_EQ_ALGORITHM
    audio_record_ctx_t *ctx = record ? (audio_record_ctx_t *)record->record_ctx : NULL;
    return ctx ? (void *)ctx->eq : NULL;
#else
    (void)record;
    return NULL;
#endif
}

void *audio_record_get_mic(audio_record_t *record)
{
    audio_record_ctx_t *ctx = record ? (audio_record_ctx_t *)record->record_ctx : NULL;
    return ctx ? (void *)ctx->mic : NULL;
}

void *audio_record_get_aec(audio_record_t *record)
{
#if CONFIG_ADK_AEC_V3_ALGORITHM
    audio_record_ctx_t *ctx = record ? (audio_record_ctx_t *)record->record_ctx : NULL;
    return ctx ? (void *)ctx->aec : NULL;
#else
    (void)record;
    return NULL;
#endif
}

