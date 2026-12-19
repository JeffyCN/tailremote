# Linux Host Contract (module 3)

## Binaries
- `trlinux` (built from linux/host + tr_media + tailrtc)

## CLI
- `trlinux start --json [--port 18989] [--bind 127.0.0.1] [--display :97] [--web-root PATH] [--token TOK] [--state PATH] [--foreground]`
- `trlinux status --json [--state PATH]`
- `trlinux stop --json [--state PATH]`

## HTTP
- `GET /status` (alias `/api/status`) -> 200 JSON: {ok,running,version,uptime_s,sessions,connected,ice_connected,dtls_connected,sctp_connected,datachannel_open,frames_in,bytes_in,host_ips,stats{frames_sent,packets_sent,bytes_sent,keyframes_sent,rtt_ms,negotiated_video_pt,...}}
- `GET /` -> web/ viewer index.html (static). `/?token=<tok>` sets cookie `tr_token`.
- `POST /offer` (alias `/api/offer`) body JSON {"type":"offer","sdp":"..."} or raw SDP. Auth required: `?token=`, `X-Auth-Token`, `Authorization: Bearer`, or cookie `tr_token`. 401 when missing/invalid. Returns JSON {"type":"answer","sdp":"..."}.
- Static files served from `--web-root` (default `web/`).

## Media/RTC wiring
- Xvfb started on `--display` (default :97, 1920x1080x24) if not already present; stopped on exit if started by host.
- tr_media capture+encode (H264 AnnexB, 30fps, 2000kbps, keyint 2s) -> `tailrtc_send_video_frame_ex` (is_avcc=0, 90kHz pts, sps/pps passed).
- `on_request_keyframe` -> `tr_media_request_keyframe`; `on_target_bitrate` -> `tr_media_set_target_bitrate`.
- tailrtc created with tailscale_only=0; host IPs (overlay addresses) passed to handle_offer.

## Input (datachannel message -> XTest)
- Binary (web/input.js compatible): 0x01 move,0x02 down,0x03 up,0x04 wheel,0x05 keydown,0x06 keyup (little-endian; normalized 0..65535 coords).
- JSON fallback: {"type":"mouse_move|mouse_down|mouse_up|click|key_down|key_up","x":0..1,"y":0..1,"button":0..2,"code":"KeyA"}.
- Injected via XTest on the configured display.

## Limits
- Single RTC session (renegotiate on subsequent offer). No SCTP/datachannel E2E verified. No audio. No HTTPS.
