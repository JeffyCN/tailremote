/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * tr_audio: ALSA capture -> Opus encode for the TailRemote Linux slice.
 *
 * Contract target: tailrtc_send_audio_packet(rtc, opus_data, len,
 * rtp_ts_48khz) from tailrtc/include/tailrtc.h.
 */

#define _GNU_SOURCE

#include "tr_audio.h"

#include <alsa/asoundlib.h>
#include <opus/opus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TR_AUDIO_MAX_PACKET 1500
#define TR_AUDIO_DEFAULT_DEVICE "default"
#define TR_AUDIO_DEFAULT_BITRATE 32000
#define TR_AUDIO_DEFAULT_COMPLEXITY 5
#define TR_AUDIO_WAIT_MS 100

struct tr_audio {
    tr_audio_config cfg;
    char *device;

    snd_pcm_t *pcm;
    OpusEncoder *enc;

    pthread_t thread;
    atomic_int stop_req;
    atomic_int started;

    pthread_mutex_t lock; /* protects stats + next_ts */
    tr_audio_stats stats;
    uint32_t next_ts;

    int16_t *frame; /* 960 * channels interleaved samples */
    uint8_t packet[TR_AUDIO_MAX_PACKET];
};

static void log_msg(tr_audio *a, const char *fmt, const char *arg)
{
    char buf[256];
    if (!a->cfg.on_log)
        return;
    snprintf(buf, sizeof(buf), fmt, arg);
    a->cfg.on_log(a->cfg.user, buf);
}

static void stats_add(tr_audio *a, int which)
{
    pthread_mutex_lock(&a->lock);
    switch (which) {
    case 0: a->stats.frames_captured++; break;
    case 1: a->stats.frames_encoded++; break;
    case 2: a->stats.xruns++; break;
    case 3: a->stats.encode_errors++; break;
    default: break;
    }
    pthread_mutex_unlock(&a->lock);
}

static int open_capture(tr_audio *a)
{
    int rc;
    unsigned int rate = TR_AUDIO_SAMPLE_RATE;
    snd_pcm_uframes_t period = TR_AUDIO_FRAME_SAMPLES;
    snd_pcm_uframes_t buffer = TR_AUDIO_FRAME_SAMPLES * 4;
    snd_pcm_hw_params_t *hw;

    rc = snd_pcm_open(&a->pcm, a->device, SND_PCM_STREAM_CAPTURE, 0);
    if (rc < 0) {
        log_msg(a, "tr_audio: cannot open capture device %s", a->device);
        return -1;
    }

    snd_pcm_hw_params_alloca(&hw);
    if ((rc = snd_pcm_hw_params_any(a->pcm, hw)) < 0 ||
        (rc = snd_pcm_hw_params_set_access(a->pcm, hw,
                                          SND_PCM_ACCESS_RW_INTERLEAVED)) < 0 ||
        (rc = snd_pcm_hw_params_set_format(a->pcm, hw, SND_PCM_FORMAT_S16_LE)) < 0 ||
        (rc = snd_pcm_hw_params_set_channels(a->pcm, hw,
                                            (unsigned int)a->cfg.channels)) < 0 ||
        (rc = snd_pcm_hw_params_set_rate_near(a->pcm, hw, &rate, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_period_size_near(a->pcm, hw, &period, 0)) < 0 ||
        (rc = snd_pcm_hw_params_set_buffer_size_near(a->pcm, hw, &buffer)) < 0 ||
        (rc = snd_pcm_hw_params(a->pcm, hw)) < 0) {
        log_msg(a, "tr_audio: ALSA hw_params failed on %s", a->device);
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
        return -1;
    }
    if (rate != TR_AUDIO_SAMPLE_RATE) {
        log_msg(a, "tr_audio: device refused 48000 Hz capture", "");
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
        return -1;
    }
    if ((rc = snd_pcm_start(a->pcm)) < 0) {
        log_msg(a, "tr_audio: snd_pcm_start failed", "");
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
        return -1;
    }
    return 0;
}

static int open_encoder(tr_audio *a)
{
    int err = 0;
    a->enc = opus_encoder_create(TR_AUDIO_SAMPLE_RATE, a->cfg.channels,
                                OPUS_APPLICATION_VOIP, &err);
    if (!a->enc || err != OPUS_OK) {
        log_msg(a, "tr_audio: opus_encoder_create failed", "");
        return -1;
    }
    opus_encoder_ctl(a->enc, OPUS_SET_BITRATE(a->cfg.bitrate_bps));
    opus_encoder_ctl(a->enc, OPUS_SET_COMPLEXITY(a->cfg.complexity));
    opus_encoder_ctl(a->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    return 0;
}

static void encode_frame(tr_audio *a)
{
    int n = opus_encode(a->enc, (const opus_int16 *)a->frame,
                        TR_AUDIO_FRAME_SAMPLES, a->packet,
                        (opus_int32)sizeof(a->packet));
    if (n <= 0) {
        stats_add(a, 3);
        return;
    }
    pthread_mutex_lock(&a->lock);
    {
        uint32_t ts = a->next_ts;
        a->next_ts += TR_AUDIO_FRAME_SAMPLES;
        a->stats.frames_encoded++;
        a->stats.rtp_ts = a->next_ts;
        pthread_mutex_unlock(&a->lock);
        if (a->cfg.on_packet)
            a->cfg.on_packet(a->cfg.user, a->packet, (size_t)n, ts);
    }
}

static void *capture_main(void *arg)
{
    tr_audio *a = arg;
    const size_t ch = (size_t)a->cfg.channels;
    const size_t frame_bytes = (size_t)TR_AUDIO_FRAME_SAMPLES * ch * sizeof(int16_t);
    size_t filled = 0;

    while (!atomic_load(&a->stop_req)) {
        snd_pcm_sframes_t got;
        size_t want;
        int w;

        /* Always wait with a timeout, so stop() stays responsive even when
         * the capture source goes idle in the middle of a frame. */
        w = snd_pcm_wait(a->pcm, TR_AUDIO_WAIT_MS);
        if (w < 0) {
            if (snd_pcm_recover(a->pcm, w, 0) < 0) {
                log_msg(a, "tr_audio: unrecoverable ALSA error", "");
                break;
            }
            stats_add(a, 2);
            filled = 0;
            continue;
        }
        if (w == 0)
            continue;

        want = (frame_bytes - filled) / (ch * sizeof(int16_t));
        got = snd_pcm_readi(a->pcm, (uint8_t *)a->frame + filled, want);
        if (got < 0) {
            int err = (int)got;
            if (err == -EPIPE || err == -ESTRPIPE) {
                stats_add(a, 2);
                snd_pcm_recover(a->pcm, err, 0);
                filled = 0;
                continue;
            }
            log_msg(a, "tr_audio: snd_pcm_readi failed", "");
            break;
        }
        filled += (size_t)got * ch * sizeof(int16_t);
        if (filled == frame_bytes) {
            stats_add(a, 0);
            encode_frame(a);
            filled = 0;
        }
    }
    return NULL;
}

tr_audio *tr_audio_create(const tr_audio_config *cfg)
{
    tr_audio *a;
    int ch;

    if (!cfg)
        return NULL;
    ch = cfg->channels ? cfg->channels : 1;
    if (ch != 1 && ch != 2)
        return NULL;

    a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->cfg = *cfg;
    a->cfg.channels = ch;
    if (!a->cfg.capture_device)
        a->cfg.capture_device = TR_AUDIO_DEFAULT_DEVICE;
    if (!a->cfg.bitrate_bps)
        a->cfg.bitrate_bps = TR_AUDIO_DEFAULT_BITRATE;
    if (!a->cfg.complexity)
        a->cfg.complexity = TR_AUDIO_DEFAULT_COMPLEXITY;

    a->device = strdup(a->cfg.capture_device);
    a->frame = calloc((size_t)TR_AUDIO_FRAME_SAMPLES * ch, sizeof(int16_t));
    if (!a->device || !a->frame) {
        free(a->device);
        free(a->frame);
        free(a);
        return NULL;
    }
    pthread_mutex_init(&a->lock, NULL);
    atomic_init(&a->stop_req, 0);
    atomic_init(&a->started, 0);
    return a;
}

int tr_audio_start(tr_audio *a)
{
    if (!a)
        return -1;
    if (atomic_load(&a->started))
        return -1;
    if (open_capture(a) < 0)
        return -1;
    if (open_encoder(a) < 0) {
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
        return -1;
    }
    atomic_store(&a->stop_req, 0);
    if (pthread_create(&a->thread, NULL, capture_main, a) != 0) {
        opus_encoder_destroy(a->enc);
        a->enc = NULL;
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
        return -1;
    }
    atomic_store(&a->started, 1);
    return 0;
}

void tr_audio_stop(tr_audio *a)
{
    if (!a || !atomic_load(&a->started))
        return;
    atomic_store(&a->stop_req, 1);
    pthread_join(a->thread, NULL);
    atomic_store(&a->started, 0);
    if (a->pcm) {
        snd_pcm_close(a->pcm);
        a->pcm = NULL;
    }
    if (a->enc) {
        opus_encoder_destroy(a->enc);
        a->enc = NULL;
    }
}

void tr_audio_destroy(tr_audio *a)
{
    if (!a)
        return;
    tr_audio_stop(a);
    pthread_mutex_destroy(&a->lock);
    free(a->device);
    free(a->frame);
    free(a);
}

void tr_audio_get_stats(const tr_audio *a, tr_audio_stats *out)
{
    tr_audio *m = (tr_audio *)a;
    if (!a || !out)
        return;
    pthread_mutex_lock(&m->lock);
    *out = a->stats;
    pthread_mutex_unlock(&m->lock);
}
