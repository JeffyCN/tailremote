/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#ifndef TR_HTTPD_H
#define TR_HTTPD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char method[8];
    char path[512];
    char query[512];
    char content_type[128];
    char authorization[256];
    char x_auth_token[128];
    char cookie[512];
    char host[256];
    char origin[512];
    char sec_fetch_site[64];
    int has_sec_fetch;
    char remote_ip[64];
    char body[65536];
    size_t body_len;
    int content_length;
} tr_http_req;

typedef struct {
    int status;
    const char *content_type;
    const char *body;
    size_t body_len;
    const char *extra_headers; /* optional, CRLF-terminated lines */
    int body_owned; /* if non-zero, httpd frees (void*)body after send */
} tr_http_resp;

typedef struct tr_httpd tr_httpd;

typedef void (*tr_http_handler)(void *user, const tr_http_req *req, tr_http_resp *resp,
                                char *body_buf, size_t body_buf_cap,
                                char *hdr_buf, size_t hdr_buf_cap);

typedef struct {
    const char *bind_addr;   /* e.g. "100.64.0.10" or "127.0.0.1" */
    uint16_t port;
    const char *web_root;
    const char *token;       /* empty or NULL => no-token mode (pair with allow_cidrs / specific bind) */
    const char *allow_cidrs; /* optional comma-separated IPv4 CIDRs, e.g. "192.0.2.0/24,127.0.0.1/32" */
    tr_http_handler handler;
    void *user;
} tr_httpd_config;

tr_httpd *tr_httpd_create(const tr_httpd_config *cfg);
int tr_httpd_start(tr_httpd *h); /* 0 ok */
void tr_httpd_stop(tr_httpd *h);
void tr_httpd_destroy(tr_httpd *h);
uint16_t tr_httpd_port(tr_httpd *h);

#ifdef __cplusplus
}
#endif
#endif
