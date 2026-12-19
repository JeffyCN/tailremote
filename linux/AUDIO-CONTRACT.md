# Linux Audio Contract (tr_audio)

Scope: Linux audio vertical slice for TailRemote. Captures PCM from ALSA,
encodes 20 ms Opus packets and hands them to the integrator in exactly the
shape of `tailrtc_send_audio_packet` (see `tailrtc/include/tailrtc.h`).

## Build

```sh
cmake -S linux -B /tmp/tr_audio_build_C
cmake --build /tmp/tr_audio_build_C -j
# outputs: libtr_audio.a, tr_audio_e2e
```

Deps (pkg-config): alsa, opus. Also links: pthread, m.

## Lifecycle

```c
tr_audio_config cfg = {0};
cfg.capture_device = "hw:Loopback,1,0"; // NULL => "default"
cfg.channels       = 1;                 // 1 = mono (default), 2 = stereo
cfg.bitrate_bps    = 32000;             // 0 => 32000
cfg.complexity     = 5;                 // 0 => 5
cfg.on_packet      = my_on_packet;      // capture-thread callback
cfg.on_log         = my_on_log;         // optional
cfg.user           = ctx;

tr_audio *a = tr_audio_create(&cfg);    // no device opened yet
tr_audio_start(a);                     // opens ALSA + Opus, starts capture thread
...
tr_audio_stop(a);                      // joins thread, closes device/encoder
tr_audio_destroy(a);                   // frees (stops first if needed)
tr_audio_get_stats(a, &stats);          // thread-safe counters
```

Fixed format: **48 kHz, S16_LE interleaved, 20 ms frames (960 samples per
channel)**. The device must accept 48 kHz; there is no resampler
(`set_rate_near` is checked to be exactly 48000 or start fails).

## Packet callback (contract to tailrtc)

```c
void on_packet(void *user, const uint8_t *opus_data, size_t len,
               uint32_t rtp_ts_48khz) {
    // opus_data/len: one complete Opus packet (RFC 6716), 20 ms.
    // rtp_ts_48khz: 48 kHz RTP timestamp; starts at 0, +960 per packet.
    tailrtc_send_audio_packet(rtc, opus_data, len, rtp_ts_48khz); // copies into ring
}
```

Encoder settings: `OPUS_APPLICATION_VOIP`, `OPUS_SIGNAL_VOICE`, VBR,
32 kbps default, complexity 5.

### Frame memory ownership
- `opus_data` points into tr_audio-owned storage **valid only during the
  callback**. The callee must copy it or consume it synchronously
  (`tailrtc_send_audio_packet` copies into its ring, so calling it directly
  from the callback is correct).
- tr_audio owns the ALSA handle, the Opus encoder, the frame buffer and the
  capture thread.

### Threading model
- **capture thread**: `snd_pcm_wait` (100 ms timeout) -> `snd_pcm_readi` ->
  assemble exactly 960 frames -> `opus_encode` -> `on_packet`. The callback
  runs on this thread.
- **caller thread**: create/start/stop/destroy/get_stats. `stop()` is bounded
  by the 100 ms wait timeout even when the source is idle.
- `on_packet` MUST NOT call `tr_audio_destroy()`/`tr_audio_stop()`.

### Timebase
- RTP timestamp is a `uint32_t` in the 48 kHz Opus clock: first packet 0,
  then exactly +960 per encoded packet (wraps naturally).
- It is a media clock, not a wall clock: no drift correction, no jitter
  buffer.

### Dropped-frame behavior
- ALSA overrun/underrun (`-EPIPE`/`-ESTRPIPE`): recovered with
  `snd_pcm_recover`, the partially assembled frame is discarded, `xruns`
  counter increments. Lost samples are **not** compensated in the timestamp
  (the next packet continues at +960; the timestamp falls behind wall clock
  by the lost amount).
- `opus_encode` failure: packet skipped, `encode_errors` increments,
  timestamp does not advance.

## End-to-end self test

`tr_audio_e2e` plays a synthetic 440 Hz sine into `hw:Loopback,0,0`, captures
from `hw:Loopback,1,0`, encodes, decodes with libopus and asserts packet
count, decode success, timestamp arithmetic, windowed RMS and 440 Hz
dominance. It prints `AUDIO-E2E: n/n`. Control knobs (must-fail direction):
`TR_TEST_SINE_HZ=1000` makes the frequency check fail, `TR_TEST_SINE_HZ=0`
(silence) makes energy and frequency fail.

## Not in this slice
- No tailrtc session wiring / signaling / DTLS / SRTP (integration lane).
- No resampling, no channel mixing (device must provide 48 kHz; mono is the
  tested path, stereo is implemented but unexercised).
- No Opus DTX/FEC/PLC, no jitter buffer, no AEC.
- No capture clock drift handling and no xrun timestamp compensation.
