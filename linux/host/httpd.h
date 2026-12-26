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
    char x_forwarded_proto[32];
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

typedef int (*tr_http_inline_status_fn)(void *user, char *buf, size_t cap);

#define TR_HTTPD_DEFAULT_COOKIE_TTL_SEC 2592000u /* 30 days */
#define TR_HTTPD_TICKET_TTL_SEC 60u

typedef struct {
    const char *bind_addr;   /* e.g. "100.64.0.10" or "127.0.0.1" */
    uint16_t port;
    const char *web_root;
    const char *token;       /* empty or NULL => no-token mode (pair with allow_cidrs / specific bind) */
    const char *allow_cidrs; /* optional comma-separated IPv4 CIDRs, e.g. "192.0.2.0/24,127.0.0.1/32" */
    uint32_t cookie_ttl_sec; /* 0 = session-only cookie, >0 = Max-Age in seconds */
    tr_http_inline_status_fn inline_status_fn; /* optional: inline window.__trInitialStatus on authed HTML */
    tr_http_handler handler;
    void *user;
} tr_httpd_config;

tr_httpd *tr_httpd_create(const tr_httpd_config *cfg);
int tr_httpd_start(tr_httpd *h); /* 0 ok */
void tr_httpd_stop(tr_httpd *h);
void tr_httpd_destroy(tr_httpd *h);
uint16_t tr_httpd_port(tr_httpd *h);

/* Auth/cookie helpers (exported for unit tests and host CLI). */
int tr_httpd_format_set_cookie(char *out, size_t cap, const char *token,
                               uint32_t max_age_sec, int secure);
int tr_httpd_escape_inline_json(const char *json, size_t json_len,
                                char *out, size_t out_cap);
int tr_httpd_token_file_load_or_create(const char *path, char *out, size_t cap,
                                       int *created_out);
int tr_httpd_mint_ticket(tr_httpd *h, char *out, size_t out_cap, uint32_t ttl_sec);
int tr_httpd_consume_ticket(tr_httpd *h, const char *key);

#ifdef __cplusplus
}
#endif
#endif
