/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * End-to-end self test for tr_audio, headless and with no real sound card:
 *
 *   synthetic 440 Hz sine -> ALSA playback hw:Loopback,0,0
 *   -> tr_audio capture hw:Loopback,1,0 -> Opus encode
 *   -> libopus decode -> frequency / energy / timestamp assertions
 *
 * Prints "AUDIO-E2E: n/n" as the last line.
 */

#define _GNU_SOURCE

#include "tr_audio.h"

#include <alsa/asoundlib.h>
#include <math.h>
#include <opus/opus.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PLAY_DEVICE "hw:Loopback,0,0"
#define CAP_DEVICE  "hw:Loopback,1,0"
#define SINE_HZ     440.0
#define SINE_AMP    0.5
#define CAPTURE_MS  1200
#define MAX_PACKETS 300

typedef struct {
    uint8_t data[1500];
    size_t len;
    uint32_t ts;
} packet_rec;

static packet_rec g_packets[MAX_PACKETS];
static int g_npackets;

static atomic_int g_play_stop;
static snd_pcm_t *g_play;

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static void *play_main(void *arg)
{
    int16_t buf[TR_AUDIO_FRAME_SAMPLES];
    double phase = 0.0;
    /* Control knob: play a different tone (or silence) to prove the checks
     * can fail. Default is the 440 Hz the detector asserts. */
    const char *env_hz = getenv("TR_TEST_SINE_HZ");
    const double play_hz = env_hz ? atof(env_hz) : SINE_HZ;
    const double step = 2.0 * M_PI * play_hz / TR_AUDIO_SAMPLE_RATE;
    int i;

    (void)arg;
    while (!atomic_load(&g_play_stop)) {
        for (i = 0; i < TR_AUDIO_FRAME_SAMPLES; i++) {
            buf[i] = (int16_t)lrint(SINE_AMP * 32767.0 * sin(phase));
            phase += step;
            if (phase > 2.0 * M_PI)
                phase -= 2.0 * M_PI;
        }
        {
            snd_pcm_sframes_t w = snd_pcm_writei(g_play, buf, TR_AUDIO_FRAME_SAMPLES);
            if (w < 0)
                snd_pcm_recover(g_play, (int)w, 0);
        }
    }
    return NULL;
}

static void on_packet(void *user, const uint8_t *data, size_t len, uint32_t ts)
{
    (void)user;
    if (g_npackets >= MAX_PACKETS)
        return;
    if (len > sizeof(g_packets[g_npackets].data))
        return;
    memcpy(g_packets[g_npackets].data, data, len);
    g_packets[g_npackets].len = len;
    g_packets[g_npackets].ts = ts;
    g_npackets++;
}

static void on_log(void *user, const char *msg)
{
    (void)user;
    fprintf(stderr, "tr_audio: %s\n", msg);
}

/* Goertzel power of one frequency over an int16 window. */
static double goertzel(const int16_t *x, int n, double freq)
{
    double w = 2.0 * M_PI * freq / TR_AUDIO_SAMPLE_RATE;
    double coeff = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < n; i++) {
        s0 = (double)x[i] + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - coeff * s1 * s2;
}

static double window_rms(const int16_t *x, int n)
{
    double acc = 0.0;
    int i;
    for (i = 0; i < n; i++)
        acc += (double)x[i] * (double)x[i];
    return sqrt(acc / n);
}

int main(void)
{
    tr_audio_config cfg;
    tr_audio *a = NULL;
    pthread_t play_thread;
    int16_t *decoded = NULL;
    int decoded_frames = 0;
    int decoded_packets = 0;
    int pass = 0, total = 0;
    int i;

    /* --- playback side: 440 Hz sine into the loopback --- */
    if (snd_pcm_open(&g_play, PLAY_DEVICE, SND_PCM_STREAM_PLAYBACK, 0) < 0) {
        fprintf(stderr, "cannot open playback %s\n", PLAY_DEVICE);
        return 2;
    }
    {
        snd_pcm_hw_params_t *hw;
        unsigned int rate = TR_AUDIO_SAMPLE_RATE;
        snd_pcm_uframes_t period = TR_AUDIO_FRAME_SAMPLES;
        snd_pcm_uframes_t buffer = TR_AUDIO_FRAME_SAMPLES * 4;
        snd_pcm_hw_params_alloca(&hw);
        if (snd_pcm_hw_params_any(g_play, hw) < 0 ||
            snd_pcm_hw_params_set_access(g_play, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0 ||
            snd_pcm_hw_params_set_format(g_play, hw, SND_PCM_FORMAT_S16_LE) < 0 ||
            snd_pcm_hw_params_set_channels(g_play, hw, 1) < 0 ||
            snd_pcm_hw_params_set_rate_near(g_play, hw, &rate, 0) < 0 ||
            snd_pcm_hw_params_set_period_size_near(g_play, hw, &period, 0) < 0 ||
            snd_pcm_hw_params_set_buffer_size_near(g_play, hw, &buffer) < 0 ||
            snd_pcm_hw_params(g_play, hw) < 0) {
            fprintf(stderr, "playback hw_params failed\n");
            return 2;
        }
        snd_pcm_prepare(g_play);
    }
    atomic_init(&g_play_stop, 0);
    pthread_create(&play_thread, NULL, play_main, NULL);
    sleep_ms(50);

    /* --- capture + encode side --- */
    memset(&cfg, 0, sizeof(cfg));
    cfg.capture_device = CAP_DEVICE;
    cfg.channels = 1;
    cfg.bitrate_bps = 32000;
    cfg.on_packet = on_packet;
    cfg.on_log = on_log;
    a = tr_audio_create(&cfg);
    if (!a || tr_audio_start(a) < 0) {
        fprintf(stderr, "tr_audio start failed\n");
        atomic_store(&g_play_stop, 1);
        pthread_join(play_thread, NULL);
        return 2;
    }
    sleep_ms(CAPTURE_MS);
    tr_audio_stop(a);
    {
        tr_audio_stats st;
        tr_audio_get_stats(a, &st);
        printf("stats: captured=%llu encoded=%llu xruns=%llu encode_errors=%llu\n",
               (unsigned long long)st.frames_captured,
               (unsigned long long)st.frames_encoded,
               (unsigned long long)st.xruns,
               (unsigned long long)st.encode_errors);
    }
    tr_audio_destroy(a);
    atomic_store(&g_play_stop, 1);
    pthread_join(play_thread, NULL);
    snd_pcm_close(g_play);

    /* --- decode loop --- */
    decoded = calloc((size_t)MAX_PACKETS * TR_AUDIO_FRAME_SAMPLES, sizeof(int16_t));
    {
        int err = 0;
        OpusDecoder *dec = opus_decoder_create(TR_AUDIO_SAMPLE_RATE, 1, &err);
        if (!dec || err != OPUS_OK) {
            fprintf(stderr, "opus_decoder_create failed\n");
            return 2;
        }
        for (i = 0; i < g_npackets; i++) {
            int n = opus_decode(dec, g_packets[i].data, (opus_int32)g_packets[i].len,
                                decoded + decoded_frames,
                                TR_AUDIO_FRAME_SAMPLES, 0);
            if (n > 0) {
                decoded_frames += n;
                decoded_packets++;
            }
        }
        opus_decoder_destroy(dec);
    }

    /* --- checks --- */
    /* 1: enough packets for one second of audio */
    total++;
    if (g_npackets >= 30) {
        pass++;
        printf("[PASS] packet count: %d packets (>= 30)\n", g_npackets);
    } else {
        printf("[FAIL] packet count: %d packets (< 30)\n", g_npackets);
    }

    /* 2: every packet decodes */
    total++;
    if (g_npackets > 0 && decoded_packets == g_npackets) {
        pass++;
        printf("[PASS] decode: %d/%d packets decoded\n", decoded_packets, g_npackets);
    } else {
        printf("[FAIL] decode: %d/%d packets decoded\n", decoded_packets, g_npackets);
    }

    /* 3: RTP timestamps advance by exactly 960 (20 ms @ 48 kHz) */
    total++;
    {
        int ok = g_npackets >= 2;
        for (i = 1; i < g_npackets; i++) {
            if (g_packets[i].ts - g_packets[i - 1].ts != TR_AUDIO_FRAME_SAMPLES)
                ok = 0;
        }
        if (ok) {
            pass++;
            printf("[PASS] rtp ts: %u -> %u, +%d per packet\n",
                   g_packets[0].ts, g_packets[g_npackets - 1].ts,
                   TR_AUDIO_FRAME_SAMPLES);
        } else {
            printf("[FAIL] rtp ts: not strictly +%d\n", TR_AUDIO_FRAME_SAMPLES);
        }
    }

    /* 4: energy: RMS of the loudest 100 ms window inside the expected band */
    total++;
    {
        const int win = TR_AUDIO_FRAME_SAMPLES * 5;
        int best_off = 0;
        double best_rms = 0.0;
        if (decoded_frames >= win) {
            for (i = 0; i + win <= decoded_frames; i += win / 2) {
                double r = window_rms(decoded + i, win);
                if (r > best_rms) {
                    best_rms = r;
                    best_off = i;
                }
            }
        }
        if (best_rms >= 2000.0 && best_rms <= 25000.0) {
            pass++;
            printf("[PASS] energy: loudest window RMS %.0f in [2000, 25000] (sine RMS %.0f)\n",
                   best_rms, SINE_AMP * 32767.0 / sqrt(2.0));
        } else {
            printf("[FAIL] energy: loudest window RMS %.0f outside [2000, 25000]\n",
                   best_rms);
        }

        /* 5: frequency: 440 Hz dominates the probe set in that window */
        total++;
        {
            static const double probes[] = { 220, 330, 440, 550, 660, 880, 1000, 1320 };
            const int nprobes = (int)(sizeof(probes) / sizeof(probes[0]));
            double p440 = 0.0, best_other = 0.0;
            int j;
            if (decoded_frames >= win) {
                p440 = goertzel(decoded + best_off, win, SINE_HZ);
                for (j = 0; j < nprobes; j++) {
                    if (probes[j] == SINE_HZ)
                        continue;
                    {
                        double p = goertzel(decoded + best_off, win, probes[j]);
                        if (p > best_other)
                            best_other = p;
                    }
                }
            }
            if (p440 > 0.0 && p440 >= 3.0 * best_other) {
                pass++;
                printf("[PASS] frequency: 440 Hz power %.3g >= 3x best other %.3g\n",
                       p440, best_other);
            } else {
                printf("[FAIL] frequency: 440 Hz power %.3g vs best other %.3g\n",
                       p440, best_other);
            }
        }
    }

    free(decoded);
    printf("AUDIO-E2E: %d/%d\n", pass, total);
    return pass == total ? 0 : 1;
}
