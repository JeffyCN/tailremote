/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#ifndef TR_AUDIO_H
#define TR_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * tr_audio: Linux audio vertical slice for TailRemote.
 *
 * ALSA capture (default hw:Loopback,1,0) -> 20 ms frames -> Opus encode ->
 * on_packet callback carrying the exact arguments of
 * tailrtc_send_audio_packet(rtc, opus_data, len, rtp_ts_48khz).
 *
 * Fixed format of this slice: 48 kHz, 20 ms frames (960 samples per
 * channel), S16_LE interleaved capture, mono or stereo Opus.
 */

#define TR_AUDIO_SAMPLE_RATE 48000
#define TR_AUDIO_FRAME_MS    20
#define TR_AUDIO_FRAME_SAMPLES (TR_AUDIO_SAMPLE_RATE * TR_AUDIO_FRAME_MS / 1000) /* 960 */

typedef struct tr_audio tr_audio;

typedef struct tr_audio_config {
    /* ALSA capture PCM name, e.g. "hw:Loopback,1,0". NULL => "default". */
    const char *capture_device;
    /* Capture/encode channels: 1 (mono, default when 0) or 2 (stereo). */
    int channels;
    /* Opus target bitrate in bit/s. 0 => 32000. */
    int bitrate_bps;
    /* Opus encoder complexity 0..10. 0 => 5. */
    int complexity;

    /*
     * Called once per encoded 20 ms Opus packet, from the capture thread.
     * opus_data points into tr_audio-owned storage that is reused right
     * after the callback returns: the callee must copy it, or pass it
     * synchronously to tailrtc_send_audio_packet (which copies into its
     * ring). rtp_ts_48khz is the 48 kHz RTP timestamp of this packet; it
     * starts at 0 and advances by exactly 960 per encoded packet.
     */
    void (*on_packet)(void *user, const uint8_t *opus_data, size_t len,
                      uint32_t rtp_ts_48khz);
    /* Optional log sink; may be NULL. */
    void (*on_log)(void *user, const char *msg);
    void *user;
} tr_audio_config;

typedef struct tr_audio_stats {
    uint64_t frames_captured; /* 20 ms frames assembled from ALSA */
    uint64_t frames_encoded;  /* frames that produced an Opus packet */
    uint64_t xruns;           /* ALSA overruns recovered */
    uint64_t encode_errors;   /* opus_encode returned <= 0 */
    uint64_t rtp_ts;          /* next RTP timestamp to be assigned */
} tr_audio_stats;

/* Allocates the handle; no audio device is opened yet. NULL on bad args. */
tr_audio *tr_audio_create(const tr_audio_config *cfg);

/* Opens the ALSA capture device + Opus encoder and starts the capture
 * thread. Returns 0 on success, negative on error. */
int tr_audio_start(tr_audio *a);

/* Signals the capture thread and joins it; closes device and encoder.
 * Safe to call when not started. */
void tr_audio_stop(tr_audio *a);

/* Frees the handle (stops first if needed). */
void tr_audio_destroy(tr_audio *a);

/* Thread-safe snapshot of the counters. */
void tr_audio_get_stats(const tr_audio *a, tr_audio_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* TR_AUDIO_H */
