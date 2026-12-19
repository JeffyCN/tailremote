# Linux Media Contract (tr_media)

Scope: Linux media vertical slice for TailRemote. Produces encoded H264
AnnexB frames and provides input injection. Integrates with `tailrtc.h`
(see `tailrtc/include/tailrtc.h`) as the frame source.

## Build

```sh
cmake -S linux -B /tmp/tr_media_build
cmake --build /tmp/tr_media_build -j
# outputs: libtr_media.a, tr_media_test
```

Deps (pkg-config): x11, xext, xfixes, xdamage, xrandr, x264, alsa.
Also links: libXtst (no .pc on this host), pthread, m.

## Video capture+encode (tr_media.c)

### Lifecycle
```c
tr_media_config cfg = {0};
cfg.display_name = ":99";        // NULL => $DISPLAY
cfg.width = 1920; cfg.height = 1080; // 0 => screen size
cfg.fps = 30;
cfg.bitrate_kbps = 2000;
cfg.keyint_sec = 2;
cfg.on_frame = my_on_frame;      // encode-thread callback
cfg.on_log   = my_on_log;        // optional
cfg.user = ctx;

tr_media *m = tr_media_create(&cfg);
tr_media_start(m);   // opens X display, starts capture+encode threads
...
tr_media_stop(m);    // joins threads, closes display/encoder
tr_media_destroy(m); // frees
```

### Frame callback (contract to tailrtc)
```c
void on_frame(void *user, const tr_media_frame *f) {
    // f->data/len: AnnexB (start codes 00 00 00 01), may contain SPS/PPS/SEI/IDR or P.
    // f->is_keyframe: 1 when IDR (NAL type 5 present). SPS/PPS precede IDR (repeat_headers=1).
    // f->pts_90khz: monotonic 90kHz timestamp (wraps uint32). Suitable for
    //   tailrtc_video_frame_t.rtp_timestamp_90khz.
    // f->sps/sps_len, f->pps/pps_len: NAL payload pointers (after start code)
    //   when present in this AU, else NULL/0. Also present inside f->data.
    // f->width/height: encoded geometry.
}
```

Mapping to `tailrtc_send_video_frame_ex`:
```c
tailrtc_video_frame_t vf = {0};
vf.codec = TAILRTC_CODEC_H264;
vf.data = f->data; vf.len = f->len;
vf.is_avcc = 0;                  // AnnexB
vf.rtp_timestamp_90khz = f->pts_90khz;
vf.is_keyframe = f->is_keyframe;
vf.sps = f->sps; vf.sps_len = f->sps_len; // optional (repeat_headers on)
vf.pps = f->pps; vf.pps_len = f->pps_len;
tailrtc_send_video_frame_ex(rtc, &vf);
```

### Control (tailrtc.h callback stubs)
```c
tr_media_request_keyframe(m);             // sets force-IDR flag; next encoded frame is IDR
tr_media_set_target_bitrate(m, bps);      // thread-safe; applied on encode thread via x264_encoder_reconfig
```
These are the local side of `tailrtc_config_t.on_request_keyframe` and
`on_target_bitrate`. Wire them directly:
```c
cfg.on_request_keyframe = [](void *u){ tr_media_request_keyframe((tr_media*)u); };
cfg.on_target_bitrate   = [](void *u, uint32_t bps){ tr_media_set_target_bitrate((tr_media*)u,bps); };
```

### Ownership / memory
- `tr_media_frame.data/sps/pps` are valid ONLY during the `on_frame` callback.
  Copy if needed (e.g. before enqueueing). tr_media frees the buffer after callback returns.
- `tr_media` owns X resources, x264 encoder, and thread state.

### Threading model
- **capture thread**: drains XDamage events, grabs root window via XShmGetImage
  (fallback XGetImage), overlays cursor via XFixesGetCursorImage, copies BGRA
  into a single-slot latest-frame buffer (mutex+cond), signals encode thread.
- **encode thread**: waits for latest frame, converts BGRA->I420 (BT.601), applies
  pending control (bitrate reconfig / force IDR), calls x264_encoder_encode,
  emits AnnexB via `on_frame` callback. Callback runs on encode thread.
- **caller thread**: create/start/stop/destroy/control. Control calls are thread-safe
  (atomic flag for keyframe, mutex for bitrate).
- `on_frame` MUST NOT call `tr_media_destroy()`.

### Timebase
- `CLOCK_MONOTONIC` sampled at capture; converted to 90kHz: `pts90 = us * 90 / 1000`.
- `x264` pts also set in 90kHz ticks. Frame callback `pts_90khz` is relative to
  `tr_media_start` (monotonic, wraps uint32 naturally).

### Capture details
- XShm (`XShmGetImage`) used when available; shared memory detached+removed on stop.
- XDamage (`XDamageReportRawRectangles`) used to track dirty state (events drained);
  capture still runs at fixed fps for deterministic pacing.
- XFixes cursor composited into BGRA buffer (alpha blend).
- XRandR used to query connected output mm size / mode for DPI; fallback to
  `DisplayWidthMM`. `tr_media_get_geometry(m,&w,&h,&dpi)` reports result.

## Input injection

### XTest path (verified in E2E on Xvfb)
```c
tr_input *in = tr_input_open_xtest(":99");   // opens own Display, checks XTEST ext
tr_input_xtest_mouse_move(in, x, y);
tr_input_xtest_mouse_button(in, button, down); // 1=left,2=mid,3=right
tr_input_xtest_key(in, keysym, down);
tr_input_xtest_query_pointer(in, &x, &y);       // for verification
tr_input_close(in);
```
Threading: own Display connection; do not share with capture. Caller serializes.

### uinput path (code present; device-creation verified, event injection not end-to-end verified)
```c
tr_input *in = tr_input_open_uinput("tailremote-uinput"); // NULL if /dev/uinput unavailable
tr_input_uinput_mouse_move(in, dx, dy);   // relative
tr_input_uinput_mouse_button(in, btn, down);
tr_input_uinput_key(in, linux_keycode, down);
tr_input_uinput_close(in);
```
Requires write access to `/dev/uinput`. Creates a virtual EV_REL+EV_KEY device.
Not end-to-end verified in this test (device creation succeeded on this host;
actual event delivery to a focused desktop session not exercised).

## Audio (ALSA capture) (code present; loopback NOT verified)

```c
tr_audio_config acfg = {0};
acfg.device = "hw:Loopback,1,0"; acfg.sample_rate=48000; acfg.channels=2; acfg.frame_samples=960;
acfg.on_packet = cb; acfg.user = ctx;
tr_audio *a = tr_audio_open(&acfg); // NULL if device unavailable
tr_audio_start(a); ...
```
Produces PCM S16LE frames via callback. Opus encoding is NOT integrated in this
slice (tailrtc expects opus packets via `tailrtc_send_audio_packet`); ALSA
capture is the first half. Loopback device (`snd-aloop`) not present on this
host so open() returned NULL - reported, not faked.

## Not in this slice
- No tailrtc session wiring / signaling / DTLS / SRTP (lane A/other).
- No Opus encoder.
- No VAAPI/NVENC hardware encode (libx264 software only).
- No Wayland capture.
- No audio end-to-end verified path.
