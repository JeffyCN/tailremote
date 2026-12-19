/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#include "tailrtc_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/stat.h>

static void set_nonblock(int s){ int f=fcntl(s,F_GETFL,0); if(f>=0) fcntl(s,F_SETFL,f|O_NONBLOCK); }
static uint64_t now_ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (uint64_t)ts.tv_sec*1000ull + ts.tv_nsec/1000000ull; }

static int parse_answer_field(const char *sdp, const char *prefix, char *out, size_t cap){
    const char *p=strstr(sdp,prefix); if(!p) return -1; p+=strlen(prefix);
    size_t i=0; while(p[i] && p[i]!='\r' && p[i]!='\n' && i+1<cap){ out[i]=p[i]; i++; } out[i]='\0'; return i>0?0:-1;
}
static uint16_t parse_answer_port(const char *sdp){
    const char *p=strstr(sdp,"a=candidate:"); if(!p) return 0;
    const char *typ=strstr(p," typ host"); if(!typ) return 0;
    const char *q=typ-1; while(q>p && *q==' ') q--;
    while(q>p && *q>='0' && *q<='9') q--;
    return (uint16_t)atoi(q+1);
}

typedef struct { int sock; struct sockaddr_in server_addr; } peer_udp_ctx_t;
static int peer_dtls_send(void *vctx, const uint8_t *buf, size_t len){
    peer_udp_ctx_t *p=(peer_udp_ctx_t*)vctx;
    ssize_t n=sendto(p->sock, buf, len, 0, (const struct sockaddr*)&p->server_addr, sizeof(p->server_addr));
    return (n<0)?-1:(int)n;
}

static int write_file(const char *path, const char *buf, size_t len){
    char tmp[512]; snprintf(tmp,sizeof(tmp),"%s.tmp",path);
    FILE *f=fopen(tmp,"wb"); if(!f) return -1;
    fwrite(buf,1,len,f); fclose(f);
    return rename(tmp,path);
}
static int read_file(const char *path, char *buf, size_t cap){
    FILE *f=fopen(path,"rb"); if(!f) return -1;
    size_t n=fread(buf,1,cap-1,f); fclose(f); buf[n]='\0'; return (int)n;
}

int main(int argc, char **argv){
    if(argc < 3){
        fprintf(stderr,"usage: %s <offer_out_file> <answer_in_file>\n", argv[0]);
        return 2;
    }
    const char *offer_out = argv[1];
    const char *answer_in = argv[2];
    unlink(offer_out);
    unlink(answer_in);

    const char *peer_ufrag = "peerufrg";
    const char *peer_pwd = "peerpassword123456789012";

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if(sock<0){perror("socket"); return 3;}
    set_nonblock(sock);
    struct sockaddr_in local; memset(&local,0,sizeof(local)); local.sin_family=AF_INET; local.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    if(bind(sock,(struct sockaddr*)&local,sizeof(local))!=0){perror("bind"); return 3;}
    socklen_t llen=sizeof(local); getsockname(sock,(struct sockaddr*)&local,&llen);
    uint16_t peer_port = ntohs(local.sin_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    if(!peer_dtls){fprintf(stderr,"dtls_create failed\n"); return 4;}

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
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    if(olen <= 0){fprintf(stderr,"offer build failed\n"); return 4;}
    if(write_file(offer_out, offer_sdp, (size_t)olen) != 0){perror("write offer"); return 4;}
    fprintf(stderr,"OFFER_READY port=%u\n", (unsigned)peer_port);

    /* wait for answer */
    char answer_sdp[65536]; answer_sdp[0]='\0';
    uint64_t deadline = now_ms() + 30000;
    while(now_ms() < deadline){
        struct stat st;
        if(stat(answer_in, &st)==0 && st.st_size > 10){
            if(read_file(answer_in, answer_sdp, sizeof(answer_sdp)) > 0) break;
        }
        usleep(50000);
    }
    if(answer_sdp[0]=='\0'){ fprintf(stderr,"no answer\n"); return 5; }
    fprintf(stderr,"ANSWER_READ len=%zu\n", strlen(answer_sdp));

    char srv_ufrag[64], srv_pwd[256], srv_fp[256];
    if(parse_answer_field(answer_sdp,"a=ice-ufrag:",srv_ufrag,sizeof(srv_ufrag))!=0){fprintf(stderr,"no srv ufrag\n"); return 3;}
    if(parse_answer_field(answer_sdp,"a=ice-pwd:",srv_pwd,sizeof(srv_pwd))!=0){fprintf(stderr,"no srv pwd\n"); return 3;}
    if(parse_answer_field(answer_sdp,"a=fingerprint:sha-256 ",srv_fp,sizeof(srv_fp))!=0){fprintf(stderr,"no srv fp\n"); return 3;}
    uint16_t srv_port = parse_answer_port(answer_sdp);
    if(srv_port==0){fprintf(stderr,"no srv port\n"); return 3;}
    fprintf(stderr,"peer: srv_port=%u ufrag=%s\n", (unsigned)srv_port, srv_ufrag);

    struct sockaddr_in saddr; memset(&saddr,0,sizeof(saddr)); saddr.sin_family=AF_INET; saddr.sin_addr.s_addr=htonl(INADDR_LOOPBACK); saddr.sin_port=htons(srv_port);
    peer_udp_ctx_t pctx; memset(&pctx,0,sizeof(pctx)); pctx.sock=sock; pctx.server_addr=saddr;

    if(tailrtc_dtls_start(peer_dtls, 0, srv_fp, peer_dtls_send, &pctx) != 0){fprintf(stderr,"dtls_start failed\n"); return 4;}

    uint8_t stun_req[256];
    const uint8_t tx_id[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
    int slen = tailrtc_stun_build_binding_request(srv_ufrag, peer_ufrag, srv_pwd, 0x1122334455667788ULL, tx_id, stun_req, sizeof(stun_req));
    if(slen <= 0){fprintf(stderr,"stun build failed\n"); return 5;}
    sendto(sock, stun_req, (size_t)slen, 0, (const struct sockaddr*)&saddr, sizeof(saddr));

    tailrtc_srtp_keys_t peer_keys; memset(&peer_keys,0,sizeof(peer_keys));
    int peer_dtls_done = 0;
    int dtls_kicked = 0;
    int ice_ok = 0;
    deadline = now_ms() + 8000;
    while(now_ms() < deadline && !peer_dtls_done){
        struct pollfd pfd; pfd.fd=sock; pfd.events=POLLIN; pfd.revents=0;
        poll(&pfd,1,20);
        if(pfd.revents & POLLIN){
            for(;;){
                uint8_t rx[2048];
                ssize_t rn = recvfrom(sock, rx, sizeof(rx), 0, NULL, NULL);
                if(rn <= 0) break;
                int kind = tailrtc_demux_packet(rx, (size_t)rn);
                if(kind == TAILRTC_PKT_STUN){
                    ice_ok = 1;
                    if(!dtls_kicked){
                        int r = tailrtc_dtls_tick(peer_dtls, &peer_keys);
                        if(r >= 0){ dtls_kicked = 1; if(r==1) peer_dtls_done=1; }
                    }
                } else if(kind == TAILRTC_PKT_DTLS){
                    ice_ok = 1;
                    if(!dtls_kicked){ dtls_kicked = 1; }
                    int r = tailrtc_dtls_feed_packet(peer_dtls, rx, (size_t)rn, &peer_keys);
                    if(r >= 0 && r == 1) peer_dtls_done = 1;
                    if(!peer_dtls_done){ int r2 = tailrtc_dtls_tick(peer_dtls, &peer_keys); if(r2==1) peer_dtls_done=1; }
                }
            }
        }
        if(ice_ok && dtls_kicked && !peer_dtls_done){
            int r = tailrtc_dtls_tick(peer_dtls, &peer_keys);
            if(r==1) peer_dtls_done=1;
        }
    }
    if(!peer_dtls_done){
        fprintf(stderr,"TIMEOUT ice_ok=%d dtls_kicked=%d\n", ice_ok, dtls_kicked);
        printf("TIMEOUT\n");
        return 6;
    }
    fprintf(stderr,"DTLS_DONE\n");
    printf("CONNECTED\n");
    fflush(stdout);

    /* keep alive 6s so tailrtc can send frames and stats update */
    uint64_t end = now_ms() + 6000;
    while(now_ms() < end){
        struct pollfd pfd; pfd.fd=sock; pfd.events=POLLIN; pfd.revents=0;
        poll(&pfd,1,50);
        if(pfd.revents & POLLIN){
            for(;;){
                uint8_t rx[2048]; ssize_t rn = recvfrom(sock, rx, sizeof(rx), 0, NULL, NULL);
                if(rn<=0) break;
                int kind = tailrtc_demux_packet(rx,(size_t)rn);
                if(kind == TAILRTC_PKT_DTLS){
                    tailrtc_dtls_feed_packet(peer_dtls, rx, (size_t)rn, &peer_keys);
                    tailrtc_dtls_tick(peer_dtls, &peer_keys);
                }
                /* drain RTP silently */
            }
        }
        tailrtc_dtls_tick(peer_dtls, &peer_keys);
    }
    close(sock);
    return 0;
}
