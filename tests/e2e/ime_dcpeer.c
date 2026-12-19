/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * ime_dcpeer: dcpeer fork for the IME-E2E test - plays a list of actions
 * read from a file, in order:
 *   {"type":...}          JSON message sent on the datachannel
 *   WAIT <ms>             pause before the next action
 *   MARK <name>           print "MARK <name>" (phase boundary for the test)
 *   GATE <name>           like MARK, then block until <gate_dir>/go-<name>
 *                         appears (deterministic phase handoff)
 * Blank lines and lines starting with '#' are skipped. One session only:
 * the host supports a single DTLS/SCTP session, so all phases share it.
 *
 * usage: ime_dcpeer <offer_out> <answer_in> <actions_file> [sent_marker] [gate_dir]
 */
#define _GNU_SOURCE
#include "tailrtc_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void set_nonblock(int s)
{
    int f = fcntl(s, F_GETFL, 0);
    if (f >= 0) fcntl(s, F_SETFL, f | O_NONBLOCK);
}

typedef struct {
    int sock;
    struct sockaddr_in server_addr;
    tailrtc_dtls_t *dtls;
    tailrtc_sctp_t *sctp;
    int dc_open_count;
    char dc_label[64];
    int dc_msg_count;
    char dc_last[512];
    size_t dc_last_len;
} peer_ctx_t;

static int peer_udp_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)vctx;
    ssize_t n = sendto(p->sock, buf, len, 0,
                      (const struct sockaddr *)&p->server_addr, sizeof(p->server_addr));
    return (n < 0) ? -1 : (int)n;
}

static int dbg_on(void)
{
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("DCPEER_DEBUG");
        v = (e && e[0] == '1') ? 1 : 0;
    }
    return v;
}

static int peer_sctp_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)vctx;
    int rc = tailrtc_dtls_write_app_data(p->dtls, buf, len);
    if (dbg_on()) printf("DBG sctp_tx len=%zu rc=%d\n", len, rc);
    return rc;
}

static void on_dc_open_cb(void *ctx, uint16_t stream_id, const char *label)
{
    peer_ctx_t *p = (peer_ctx_t *)ctx;
    (void)stream_id;
    p->dc_open_count++;
    snprintf(p->dc_label, sizeof(p->dc_label), "%s", label ? label : "");
}

static void on_dc_msg_cb(void *ctx, uint16_t stream_id, uint32_t ppid,
                         const uint8_t *data, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)ctx;
    (void)stream_id;
    (void)ppid;
    p->dc_msg_count++;
    p->dc_last_len = len;
    size_t n = len < sizeof(p->dc_last) - 1 ? len : sizeof(p->dc_last) - 1;
    if (n > 0 && data) memcpy(p->dc_last, data, n);
    p->dc_last[n] = '\0';
    printf("DC_RECV len=%zu %s\n", len, p->dc_last);
    const char *lp = getenv("DCPEER_RECV_LOG");
    if (lp && lp[0]) {
        FILE *lf = fopen(lp, "ab");
        if (lf) {
            fwrite(data, 1, len, lf);
            fputc('\n', lf);
            fclose(lf);
        }
    }
}

static int parse_answer_field(const char *sdp, const char *prefix, char *out, size_t cap)
{
    const char *p = strstr(sdp, prefix);
    if (!p) return -1;
    p += strlen(prefix);
    size_t i = 0;
    while (p[i] && p[i] != '\r' && p[i] != '\n' && i + 1 < cap) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static uint16_t parse_answer_port(const char *sdp)
{
    const char *p = strstr(sdp, "a=candidate:");
    if (!p) return 0;
    const char *typ = strstr(p, " typ host");
    if (!typ) return 0;
    const char *q = typ - 1;
    while (q > p && *q == ' ') q--;
    while (q > p && *q >= '0' && *q <= '9') q--;
    return (uint16_t)atoi(q + 1);
}

static int write_file(const char *path, const char *buf, size_t len)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    fwrite(buf, 1, len, f);
    fclose(f);
    return rename(tmp, path);
}

static int read_file(const char *path, char *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static void write_marker(const char *path)
{
    if (!path) return;
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs("sent\n", f);
        fclose(f);
    }
}

#define MAX_MSGS 64
#define MSG_MAX 4096

enum act_type { ACT_MSG, ACT_WAIT, ACT_MARK, ACT_GATE };
static struct {
    enum act_type type;
    char text[MSG_MAX];
    int ms;
} g_acts[MAX_MSGS];
static int g_nacts = 0;

static void load_acts(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "cannot open actions file %s\n", path);
        exit(3);
    }
    char line[MSG_MAX];
    while (g_nacts < MAX_MSGS && fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
        if (n == 0 || line[0] == '#') continue;
        if (strncmp(line, "WAIT ", 5) == 0) {
            g_acts[g_nacts].type = ACT_WAIT;
            g_acts[g_nacts].ms = atoi(line + 5);
            g_nacts++;
        } else if (strncmp(line, "MARK ", 5) == 0) {
            g_acts[g_nacts].type = ACT_MARK;
            snprintf(g_acts[g_nacts].text, MSG_MAX, "%s", line + 5);
            g_nacts++;
        } else if (strncmp(line, "GATE ", 5) == 0) {
            g_acts[g_nacts].type = ACT_GATE;
            snprintf(g_acts[g_nacts].text, MSG_MAX, "%s", line + 5);
            g_nacts++;
        } else {
            g_acts[g_nacts].type = ACT_MSG;
            snprintf(g_acts[g_nacts].text, MSG_MAX, "%s", line);
            g_nacts++;
        }
    }
    fclose(f);
}

static int gate_exists(const char *dir, const char *name) {
    if (!dir || !dir[0]) return 1; /* no gate dir: never block */
    char p[1024];
    snprintf(p, sizeof(p), "%s/go-%s", dir, name);
    struct stat st;
    return stat(p, &st) == 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <offer_out> <answer_in> <actions_file> [sent_marker]\n", argv[0]);
        return 2;
    }
    const char *offer_out = argv[1];
    const char *answer_in = argv[2];
    const char *sent_marker = argc > 4 ? argv[4] : NULL;
    const char *gate_dir = argc > 5 ? argv[5] : NULL;
    load_acts(argv[3]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    unlink(offer_out);
    unlink(answer_in);
    if (sent_marker) unlink(sent_marker);

    const char *peer_ufrag = "peerufrg";
    const char *peer_pwd = "peerpassword123456789012";

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { perror("socket"); return 3; }
    set_nonblock(sock);
    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) != 0) { perror("bind"); return 3; }
    socklen_t llen = sizeof(local);
    getsockname(sock, (struct sockaddr *)&local, &llen);
    uint16_t peer_port = ntohs(local.sin_port);

    peer_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sock = sock;

    tailrtc_dtls_t *dtls = tailrtc_dtls_create();
    if (!dtls) { fprintf(stderr, "dtls_create failed\n"); return 4; }
    ctx.dtls = dtls;

    char offer_sdp[4096];
    int olen = snprintf(offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 1001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104 105\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=sendrecv\r\n"
        "a=rtcp-mux\r\n"
        "a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=rtcp-fb:104 nack\r\n"
        "a=rtcp-fb:104 nack pli\r\n"
        "a=rtcp-fb:104 transport-cc\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "a=rtpmap:105 rtx/90000\r\n"
        "a=fmtp:105 apt=104\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=mid:1\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:262144\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(dtls));
    if (olen <= 0) { fprintf(stderr, "offer build failed\n"); return 4; }
    if (write_file(offer_out, offer_sdp, (size_t)olen) != 0) { perror("write offer"); return 4; }
    printf("OFFER_READY port=%u\n", (unsigned)peer_port);

    /* Wait for the host's answer SDP. */
    char answer_sdp[65536];
    answer_sdp[0] = '\0';
    uint64_t deadline = now_ms() + 30000;
    while (now_ms() < deadline) {
        struct stat st;
        if (stat(answer_in, &st) == 0 && st.st_size > 10 &&
            read_file(answer_in, answer_sdp, sizeof(answer_sdp)) > 0) {
            break;
        }
        usleep(50000);
    }
    if (answer_sdp[0] == '\0') { printf("TIMEOUT phase=answer\n"); return 5; }
    printf("ANSWER_READ len=%zu\n", strlen(answer_sdp));

    char srv_ufrag[64], srv_pwd[256], srv_fp[256], sctp_port_str[32];
    if (parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) != 0) { fprintf(stderr, "no srv ufrag\n"); return 3; }
    if (parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) != 0) { fprintf(stderr, "no srv pwd\n"); return 3; }
    if (parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) != 0) { fprintf(stderr, "no srv fp\n"); return 3; }
    uint16_t srv_port = parse_answer_port(answer_sdp);
    if (srv_port == 0) { fprintf(stderr, "no srv port\n"); return 3; }
    uint16_t srv_sctp_port = 0;
    if (parse_answer_field(answer_sdp, "a=sctp-port:", sctp_port_str, sizeof(sctp_port_str)) == 0) {
        srv_sctp_port = (uint16_t)atoi(sctp_port_str);
    }
    printf("HOST port=%u sctp_port=%u\n", (unsigned)srv_port, (unsigned)srv_sctp_port);

    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    saddr.sin_port = htons(srv_port);
    ctx.server_addr = saddr;

    if (tailrtc_dtls_start(dtls, 0, srv_fp, peer_udp_send, &ctx) != 0) {
        fprintf(stderr, "dtls_start failed\n");
        return 4;
    }

    tailrtc_srtp_keys_t keys;
    memset(&keys, 0, sizeof(keys));

    int ice_ok = 0;
    int dtls_done = 0;
    int sctp_started = 0;
    int sctp_printed = 0;
    int dcep_sent = 0;
    int dc_open_printed = 0;
    int act_sent = 0;
    uint64_t t_next_msg = 0;
    int waiting_gate = 0;
    uint64_t gate_since = 0;
    char gate_name[128] = {0};
    int stun_seq = 0;
    uint64_t last_stun = 0;
    uint64_t t0 = now_ms();
    uint64_t t_dtls_deadline = t0 + 15000;
    uint64_t t_sctp_deadline = 0;
    uint64_t t_dc_deadline = 0;
    uint64_t t_keep_deadline = 0;
    uint64_t last_dbg = 0;

    for (;;) {
        uint64_t now = now_ms();

        /* Drain UDP: STUN keeps ICE alive, DTLS carries handshake + SCTP. */
        for (;;) {
            uint8_t rx[2048];
            ssize_t rn = recvfrom(sock, rx, sizeof(rx), 0, NULL, NULL);
            if (rn <= 0) break;
            tailrtc_pkt_kind_t kind = tailrtc_demux_packet(rx, (size_t)rn);
            if (kind == TAILRTC_PKT_STUN) {
                ice_ok = 1;
            } else if (kind == TAILRTC_PKT_DTLS) {
                tailrtc_dtls_feed_packet(dtls, rx, (size_t)rn, &keys);
            }
        }

        if (last_stun == 0 || now - last_stun >= 5000) {
            uint8_t stun_req[256];
            uint8_t tx_id[12];
            memset(tx_id, 0, sizeof(tx_id));
            stun_seq++;
            tx_id[0] = (uint8_t)stun_seq;
            int slen = tailrtc_stun_build_binding_request(
                srv_ufrag, peer_ufrag, srv_pwd, 0x1122334455667788ULL + (uint64_t)stun_seq,
                tx_id, stun_req, sizeof(stun_req));
            if (slen > 0) {
                sendto(sock, stun_req, (size_t)slen, 0,
                       (const struct sockaddr *)&saddr, sizeof(saddr));
            }
            last_stun = now;
        }

        if (!dtls_done) {
            int r = tailrtc_dtls_tick(dtls, &keys);
            if (r == 1 || tailrtc_dtls_is_connected(dtls)) dtls_done = 1;
            if (!dtls_done && now > t_dtls_deadline) {
                printf("TIMEOUT phase=dtls ice_ok=%d\n", ice_ok);
                return 6;
            }
        }

        if (dtls_done && tailrtc_dtls_is_connected(dtls)) {
            if (!sctp_started) {
                tailrtc_sctp_config_t scfg;
                memset(&scfg, 0, sizeof(scfg));
                scfg.local_port = srv_sctp_port ? srv_sctp_port : 5000u;
                scfg.remote_port = srv_sctp_port ? srv_sctp_port : 5000u;
                scfg.is_client = 1;
                scfg.cb_ctx = &ctx;
                scfg.send_cb = peer_sctp_send;
                scfg.on_dc_open = on_dc_open_cb;
                scfg.on_dc_message = on_dc_msg_cb;
                ctx.sctp = tailrtc_sctp_create(&scfg);
                if (!ctx.sctp) { fprintf(stderr, "sctp_create failed\n"); return 4; }
                tailrtc_sctp_start(ctx.sctp, now);
                sctp_started = 1;
                t_sctp_deadline = now + 15000;
                printf("DTLS_DONE\nSCTP_STARTED\n");
            }

            uint8_t app[1600];
            for (;;) {
                int n = tailrtc_dtls_read_app_data(dtls, app, sizeof(app));
                if (n > 0) {
                    int frc = tailrtc_sctp_feed_packet(ctx.sctp, app, (size_t)n, now_ms());
                    if (dbg_on()) printf("DBG app_rx len=%d feed_rc=%d\n", n, frc);
                    continue;
                }
                break;
            }
            tailrtc_sctp_tick(ctx.sctp, now);
            tailrtc_dtls_flush_tx(dtls);
            if (dbg_on() && now - last_dbg > 1000) {
                printf("DBG state established=%d dc_open=%d\n",
                       tailrtc_sctp_is_established(ctx.sctp),
                       tailrtc_sctp_is_dc_open(ctx.sctp));
                last_dbg = now;
            }

            if (!tailrtc_sctp_is_established(ctx.sctp)) {
                if (now > t_sctp_deadline) {
                    printf("TIMEOUT phase=sctp\n");
                    return 7;
                }
            } else if (!sctp_printed) {
                printf("SCTP_ESTABLISHED\n");
                sctp_printed = 1;
                t_dc_deadline = now + 15000;
            }

            if (sctp_printed && !dcep_sent) {
                uint8_t dcep[12 + 5];
                memset(dcep, 0, sizeof(dcep));
                dcep[0] = 0x03;            /* DATA_CHANNEL_OPEN */
                dcep[1] = 0x00;            /* reliable, ordered */
                dcep[9] = 5;               /* label length */
                memcpy(dcep + 12, "input", 5);
                if (tailrtc_sctp_send_message(ctx.sctp, 0u, 50u, dcep, sizeof(dcep), now) == 0) {
                    dcep_sent = 1;
                    printf("DCEP_OPEN_SENT label=input\n");
                }
            }

            if (dcep_sent && !dc_open_printed && tailrtc_sctp_is_dc_open(ctx.sctp)) {
                dc_open_printed = 1;
                printf("DC_OPEN label=%s\n", ctx.dc_open_count ? ctx.dc_label : "input");
            }

            if (waiting_gate) {
                if (gate_exists(gate_dir, gate_name)) {
                    waiting_gate = 0;
                    t_next_msg = now;
                    printf("GATE_OPEN %s\n", gate_name);
                } else if (now > gate_since + 60000) {
                    printf("TIMEOUT phase=gate name=%s\n", gate_name);
                    return 9;
                }
            }

            if (dc_open_printed && !waiting_gate && act_sent < g_nacts && now >= t_next_msg) {
                if (g_acts[act_sent].type == ACT_WAIT) {
                    t_next_msg = now + (uint64_t)g_acts[act_sent].ms;
                    act_sent++;
                } else if (g_acts[act_sent].type == ACT_MARK) {
                    printf("MARK %s\n", g_acts[act_sent].text);
                    act_sent++;
                } else if (g_acts[act_sent].type == ACT_GATE) {
                    snprintf(gate_name, sizeof(gate_name), "%s", g_acts[act_sent].text);
                    printf("MARK %s\n", gate_name);
                    waiting_gate = 1;
                    gate_since = now;
                    act_sent++;
                } else {
                    const char *msg = g_acts[act_sent].text;
                    int e = tailrtc_sctp_enqueue_text(ctx.sctp, msg, strlen(msg));
                    if (e == 0) {
                        act_sent++;
                        t_next_msg = now + 300;
                        printf("DC_SENT %s\n", msg);
                        if (act_sent == g_nacts) {
                            t_keep_deadline = now + 3000;
                            write_marker(sent_marker);
                            printf("ACTS_SENT %d\n", act_sent);
                        }
                    } else if (now > t_dc_deadline) {
                        printf("TIMEOUT phase=enqueue rc=%d\n", e);
                        return 8;
                    }
                }
            }

            if (!dc_open_printed && sctp_printed && now > t_dc_deadline) {
                printf("TIMEOUT phase=datachannel\n");
                return 8;
            }
            if (act_sent == g_nacts && !waiting_gate && t_keep_deadline && now > t_keep_deadline) {
                printf("DONE\n");
                return 0;
            }
        }

        usleep(5000);
    }
}
