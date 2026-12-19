/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * clip_dcpeer: receive-only peer for clipboard push e2e.
 * Connects like dcpeer/ime_dcpeer, then records every DC message to recv_log
 * (one line per message: the raw payload bytes followed by newline).
 * usage: clip_dcpeer <offer_out> <answer_in> <recv_log> [ready_marker]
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
static void set_nonblock(int s){ int f=fcntl(s,F_GETFL,0); if(f>=0) fcntl(s,F_SETFL,f|O_NONBLOCK); }

typedef struct {
    int sock;
    struct sockaddr_in server_addr;
    tailrtc_dtls_t *dtls;
    tailrtc_sctp_t *sctp;
    int dc_open_count;
    char dc_label[64];
    int dc_msg_count;
    FILE *logf;
} peer_ctx_t;

static int peer_udp_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)vctx;
    ssize_t n = sendto(p->sock, buf, len, 0,
                      (const struct sockaddr *)&p->server_addr, sizeof(p->server_addr));
    return (n < 0) ? -1 : (int)n;
}
static int peer_sctp_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)vctx;
    return tailrtc_dtls_write_app_data(p->dtls, buf, len);
}
static void on_dc_open_cb(void *ctx, uint16_t stream_id, const char *label)
{
    peer_ctx_t *p = (peer_ctx_t *)ctx; (void)stream_id;
    p->dc_open_count++;
    snprintf(p->dc_label, sizeof(p->dc_label), "%s", label ? label : "");
    printf("DC_OPEN label=%s\n", p->dc_label); fflush(stdout);
}
static void on_dc_msg_cb(void *ctx, uint16_t stream_id, uint32_t ppid,
                         const uint8_t *data, size_t len)
{
    peer_ctx_t *p = (peer_ctx_t *)ctx; (void)stream_id; (void)ppid;
    p->dc_msg_count++;
    printf("DC_RECV len=%zu ", len);
    fwrite(data, 1, len, stdout);
    printf("\n");
    fflush(stdout);
    if (p->logf) {
        fwrite(data, 1, len, p->logf);
        fputc('\n', p->logf);
        fflush(p->logf);
    }
}
static int parse_answer_field(const char *sdp, const char *prefix, char *out, size_t cap)
{
    const char *p = strstr(sdp, prefix);
    if (!p) return -1;
    p += strlen(prefix);
    size_t i = 0;
    while (p[i] && p[i] != '\r' && p[i] != '\n' && i + 1 < cap) { out[i] = p[i]; i++; }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}
static uint16_t parse_answer_port(const char *sdp)
{
    const char *p = strstr(sdp, "a=candidate:");
    if (!p) return 0;
    const char *typ = strstr(p, " typ host");
    if (!typ) return 0;
    /* find port: candidate:... 1 udp prio ip PORT typ host */
    char line[512]; size_t n=0; while(p[n] && p[n]!='\n' && p[n]!='\r' && n+1<sizeof(line)){line[n]=p[n];n++;} line[n]='\0';
    char foundation[64], proto[16], ip[64], type[32];
    unsigned int comp=0, prio=0, port=0;
    if (sscanf(line, "a=candidate:%63s %u %15s %u %63s %u typ %31s", foundation,&comp,proto,&prio,ip,&port,type) == 7) {
        return (uint16_t)port;
    }
    return 0;
}
static int read_file(const char *path, char *out, size_t cap)
{
    FILE *f=fopen(path,"rb"); if(!f) return -1;
    size_t n=fread(out,1,cap-1,f); fclose(f); out[n]='\0'; return (int)n;
}
static int write_file(const char *path, const char *buf, size_t len)
{
    FILE *f=fopen(path,"wb"); if(!f) return -1;
    size_t n=fwrite(buf,1,len,f); fclose(f); return n==len?0:-1;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s <offer_out> <answer_in> <recv_log> [ready_marker]\n", argv[0]);
        return 2;
    }
    const char *offer_out = argv[1];
    const char *answer_in = argv[2];
    const char *recv_log = argv[3];
    const char *ready_marker = (argc > 4) ? argv[4] : NULL;
    unlink(offer_out); unlink(answer_in); unlink(recv_log);

    FILE *logf = fopen(recv_log, "wb");
    if (!logf) { perror("recv_log"); return 3; }

    uint8_t cert_der[4096]; size_t cert_der_len = sizeof(cert_der);
    uint8_t fp[32];
    if (tailrtc_crypto_gen_selfsigned_cert(cert_der, &cert_der_len, fp) != 0) {
        fprintf(stderr, "cert gen failed\n"); return 3;
    }

    peer_ctx_t P; memset(&P,0,sizeof(P));
    P.logf = logf;
    P.sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (P.sock < 0) { perror("socket"); return 3; }
    struct sockaddr_in laddr; memset(&laddr,0,sizeof(laddr));
    laddr.sin_family=AF_INET; laddr.sin_addr.s_addr=htonl(INADDR_LOOPBACK); laddr.sin_port=0;
    if (bind(P.sock,(struct sockaddr*)&laddr,sizeof(laddr))!=0){ perror("bind"); return 3; }
    socklen_t llen=sizeof(laddr); getsockname(P.sock,(struct sockaddr*)&laddr,&llen);
    uint16_t local_port = ntohs(laddr.sin_port);
    set_nonblock(P.sock);

    uint8_t cookie[8];
    for (int i=0;i<8;i++) cookie[i] = (uint8_t)(rand() & 0xff);
    char cookie_hex[32], pwd[64];
    for (int i=0;i<8;i++) snprintf(cookie_hex+i*2, 3, "%02x", cookie[i]);
    snprintf(pwd,sizeof(pwd),"clippeer-pwd-%d-%ld", getpid(), (long)time(NULL));

    char offer_sdp[4096];
    int olen = snprintf(offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 1 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=ice-options:trickle\r\n"
        "a=fingerprint:sha-256 %02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X:%02X\r\n"
        "a=setup:actpass\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=mid:0\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:262144\r\n"
        "a=candidate:1 1 udp 2130706431 127.0.0.1 %u typ host\r\n",
        cookie_hex, pwd,
        fp[0],fp[1],fp[2],fp[3],fp[4],fp[5],fp[6],fp[7],
        fp[8],fp[9],fp[10],fp[11],fp[12],fp[13],fp[14],fp[15],
        fp[16],fp[17],fp[18],fp[19],fp[20],fp[21],fp[22],fp[23],
        fp[24],fp[25],fp[26],fp[27],fp[28],fp[29],fp[30],fp[31],
        (unsigned)local_port);
    if (olen <= 0) { fprintf(stderr, "offer build failed\n"); return 4; }
    if (write_file(offer_out, offer_sdp, (size_t)olen) != 0) { perror("write offer"); return 4; }

    char answer_sdp[65536]; answer_sdp[0]='\0';
    uint64_t deadline = now_ms() + 15000;
    while (now_ms() < deadline) {
        struct stat st;
        if (stat(answer_in, &st) == 0 && st.st_size > 10 && read_file(answer_in, answer_sdp, sizeof(answer_sdp)) > 0) break;
        usleep(50000);
    }
    if (answer_sdp[0] == '\0') { printf("TIMEOUT phase=answer\n"); return 5; }

    char remote_ufrag[64], remote_pwd[256], remote_fphex[256];
    if (parse_answer_field(answer_sdp, "a=ice-ufrag:", remote_ufrag, sizeof(remote_ufrag))!=0 ||
        parse_answer_field(answer_sdp, "a=ice-pwd:", remote_pwd, sizeof(remote_pwd))!=0 ||
        parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", remote_fphex, sizeof(remote_fphex))!=0) {
        fprintf(stderr, "parse answer failed\n"); return 5;
    }
    uint16_t remote_port = parse_answer_port(answer_sdp);
    if (remote_port == 0) { fprintf(stderr, "no port in answer\n"); return 5; }
    memset(&P.server_addr,0,sizeof(P.server_addr));
    P.server_addr.sin_family=AF_INET;
    P.server_addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    P.server_addr.sin_port=htons(remote_port);

    uint8_t rf[32];
    if (tailrtc_parse_fingerprint_hex(remote_fphex, rf) != 0) { fprintf(stderr,"bad fp\n"); return 5; }

    char local_fp[128];
    tailrtc_format_fingerprint_hex(fp, local_fp, sizeof(local_fp));

    P.dtls = tailrtc_dtls_create(&(tailrtc_dtls_config_t){
        .role = TAILRTC_DTLS_ROLE_SERVER,
        .cert_der = cert_der, .cert_der_len = cert_der_len,
        .fingerprint = fp,
        .on_handshake_complete = NULL, .on_application_data = NULL, .on_error = NULL, .user_data = &P
    });
    if (!P.dtls) { fprintf(stderr,"dtls create failed\n"); return 6; }
    tailrtc_dtls_set_expected_peer_fingerprint(P.dtls, rf);
    tailrtc_dtls_set_udp_send_callback(P.dtls, peer_udp_send, &P);

    P.sctp = tailrtc_sctp_create(&(tailrtc_sctp_config_t){
        .send_cb = peer_sctp_send, .user_data = &P,
        .on_open = on_dc_open_cb, .on_message = on_dc_msg_cb
    });
    if (!P.sctp) { fprintf(stderr,"sctp create failed\n"); return 6; }

    /* ICE-lite responder: reply to binding request */
    int ice_done = 0;
    uint64_t t0 = now_ms();
    while (now_ms() - t0 < 10000) {
        uint8_t buf[2048];
        struct sockaddr_in from; socklen_t fl=sizeof(from);
        ssize_t n = recvfrom(P.sock, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
        if (n > 0) {
            tailrtc_stun_msg_t req;
            if (tailrtc_stun_parse(&req, buf, (size_t)n) == 0 && req.header.type == TAILRTC_STUN_BINDING_REQUEST) {
                /* check username */
                uint8_t resp[512];
                size_t resp_len = 0;
                /* simple binding success response */
                tailrtc_stun_msg_t sm;
                memset(&sm,0,sizeof(sm));
                sm.header.type = TAILRTC_STUN_BINDING_SUCCESS;
                memcpy(sm.header.transaction_id, req.header.transaction_id, 12);
                /* XOR-MAPPED-ADDRESS */
                uint8_t xma[8];
                xma[0]=0; xma[1]=0x01; /* family ipv4 */
                uint16_t xport = ntohs(from.sin_port) ^ 0x2112;
                xma[2]=(uint8_t)(xport>>8); xma[3]=(uint8_t)(xport&0xff);
                uint32_t xaddr = ntohl(from.sin_addr.s_addr) ^ 0x2112A442u;
                xma[4]=(uint8_t)(xaddr>>24); xma[5]=(uint8_t)((xaddr>>16)&0xff); xma[6]=(uint8_t)((xaddr>>8)&0xff); xma[7]=(uint8_t)(xaddr&0xff);
                sm.attrs[sm.attr_count].type = TAILRTC_STUN_ATTR_XOR_MAPPED_ADDRESS;
                sm.attrs[sm.attr_count].length = 8;
                memcpy(sm.attrs[sm.attr_count].value, xma, 8);
                sm.attr_count++;
                /* username echo */
                /* find username attr */
                for(size_t ai=0; ai<req.attr_count; ai++){
                    if(req.attrs[ai].type==TAILRTC_STUN_ATTR_USERNAME){
                        sm.attrs[sm.attr_count].type = TAILRTC_STUN_ATTR_USERNAME;
                        sm.attrs[sm.attr_count].length = req.attrs[ai].length;
                        memcpy(sm.attrs[sm.attr_count].value, req.attrs[ai].value, req.attrs[ai].length);
                        sm.attr_count++;
                        break;
                    }
                }
                /* MESSAGE-INTEGRITY */
                /* we need to compute MI over response with MI placeholder */
                /* Use tailrtc_stun_write? easier: use library helper */
                /* tailrtc_stun_serialize with integrity key */
                /* build response with short-term key = pwd */
                /* easiest: use tailrtc's ice/stun helpers by constructing manually */
                (void)resp; (void)resp_len;
                /* Use tailrtc_stun_serialize with key */
                uint8_t stun_resp[512];
                /* add MI attr */
                sm.attrs[sm.attr_count].type = TAILRTC_STUN_ATTR_MESSAGE_INTEGRITY;
                sm.attrs[sm.attr_count].length = 20;
                memset(sm.attrs[sm.attr_count].value, 0, 20);
                sm.attr_count++;
                size_t slen = 0;
                if (tailrtc_stun_serialize(&sm, stun_resp, sizeof(stun_resp), &slen,
                        (const uint8_t*)pwd, strlen(pwd), 1) == 0) {
                    sendto(P.sock, stun_resp, slen, 0, (struct sockaddr*)&from, sizeof(from));
                }
                ice_done = 1;
            } else {
                /* DTLS/SCTP packet */
                tailrtc_dtls_read_srtp_packet(P.dtls, buf, (size_t)n);
            }
        }
        /* pump dtls */
        tailrtc_dtls_do_handshake(P.dtls);
        if (tailrtc_dtls_is_established(P.dtls)) {
            tailrtc_sctp_tick(P.sctp);
            if (P.dc_open_count > 0) {
                printf("CONNECTED dc_open=%d\n", P.dc_open_count); fflush(stdout);
                if (ready_marker) { FILE *rfp=fopen(ready_marker,"wb"); if(rfp){fputs("ready\n",rfp); fclose(rfp);} }
                break;
            }
        }
        usleep(10000);
    }
    if (P.dc_open_count <= 0) { printf("TIMEOUT phase=connect ice_done=%d\n", ice_done); return 6; }

    /* receive loop */
    uint64_t end = now_ms() + 60000;
    while (now_ms() < end) {
        uint8_t buf[4096];
        struct sockaddr_in from; socklen_t fl=sizeof(from);
        ssize_t n = recvfrom(P.sock, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr*)&from, &fl);
        if (n > 0) {
            tailrtc_stun_msg_t req;
            if (tailrtc_stun_parse(&req, buf, (size_t)n) == 0 && req.header.type == TAILRTC_STUN_BINDING_REQUEST) {
                /* respond to keepalive */
                tailrtc_stun_msg_t sm; memset(&sm,0,sizeof(sm));
                sm.header.type = TAILRTC_STUN_BINDING_SUCCESS;
                memcpy(sm.header.transaction_id, req.header.transaction_id, 12);
                uint8_t xma[8]; xma[0]=0;xma[1]=0x01; uint16_t xport=ntohs(from.sin_port)^0x2112; xma[2]=(uint8_t)(xport>>8);xma[3]=(uint8_t)(xport&0xff);
                uint32_t xaddr=ntohl(from.sin_addr.s_addr)^0x2112A442u; xma[4]=(uint8_t)(xaddr>>24);xma[5]=(uint8_t)((xaddr>>16)&0xff);xma[6]=(uint8_t)((xaddr>>8)&0xff);xma[7]=(uint8_t)(xaddr&0xff);
                sm.attrs[sm.attr_count].type=TAILRTC_STUN_ATTR_XOR_MAPPED_ADDRESS; sm.attrs[sm.attr_count].length=8; memcpy(sm.attrs[sm.attr_count].value,xma,8); sm.attr_count++;
                for(size_t ai=0;ai<req.attr_count;ai++){ if(req.attrs[ai].type==TAILRTC_STUN_ATTR_USERNAME){ sm.attrs[sm.attr_count]=req.attrs[ai]; sm.attr_count++; break; } }
                sm.attrs[sm.attr_count].type=TAILRTC_STUN_ATTR_MESSAGE_INTEGRITY; sm.attrs[sm.attr_count].length=20; memset(sm.attrs[sm.attr_count].value,0,20); sm.attr_count++;
                uint8_t stun_resp[512]; size_t slen=0;
                if (tailrtc_stun_serialize(&sm, stun_resp, sizeof(stun_resp), &slen, (const uint8_t*)pwd, strlen(pwd), 1)==0)
                    sendto(P.sock, stun_resp, slen, 0, (struct sockaddr*)&from, sizeof(from));
                continue;
            }
            tailrtc_dtls_read_srtp_packet(P.dtls, buf, (size_t)n);
        }
        tailrtc_dtls_do_handshake(P.dtls);
        tailrtc_sctp_tick(P.sctp);
        usleep(10000);
    }
    printf("DONE msgs=%d\n", P.dc_msg_count);
    fclose(logf);
    tailrtc_sctp_destroy(P.sctp);
    tailrtc_dtls_destroy(P.dtls);
    close(P.sock);
    return 0;
}
