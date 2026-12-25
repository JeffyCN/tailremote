/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "httpd.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TR_MAX_CIDRS 32

typedef struct {
    uint32_t net;  /* host byte order, masked */
    uint32_t mask; /* host byte order */
} tr_cidr_t;

#define TR_HTTPD_READ_BUF_CAP 16384u
#define TR_HTTPD_RESP_BUF_CAP 65536u

struct tr_httpd {
    tr_httpd_config cfg;
    int listen_fd;
    volatile int running;
    pthread_t thread;
    uint16_t bound_port;
    tr_cidr_t cidrs[TR_MAX_CIDRS];
    size_t cidr_count;
    /* Heap scratch buffers reused across serial connections (musl 128 KB stack safe) */
    tr_http_req *req_buf;
    char *read_buf;
    char *resp_buf;
};

static int parse_cidrs(const char *spec, tr_cidr_t *out, size_t cap, size_t *count_out) {
    *count_out = 0;
    if (!spec || !spec[0]) return 0;
    const char *p = spec;
    while (*p && *count_out < cap) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        const char *end = p;
        while (*end && *end != ',') end++;
        char tok[64];
        size_t len = (size_t)(end - p);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
        if (len == 0 || len >= sizeof(tok)) return -1;
        memcpy(tok, p, len);
        tok[len] = '\0';

        int prefix = 32;
        char *slash = strchr(tok, '/');
        if (slash) {
            *slash = '\0';
            char *ep = NULL;
            long v = strtol(slash + 1, &ep, 10);
            if (!ep || *ep != '\0' || v < 0 || v > 32) return -1;
            prefix = (int)v;
        }
        struct in_addr ina;
        if (inet_pton(AF_INET, tok, &ina) != 1) return -1;
        uint32_t ip_h = ntohl(ina.s_addr);
        uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
        out[*count_out].net = ip_h & mask;
        out[*count_out].mask = mask;
        (*count_out)++;
        p = (*end == ',') ? end + 1 : end;
    }
    return 0;
}

static int ip_allowed(const tr_httpd *h, const struct in_addr *addr) {
    if (h->cidr_count == 0) return 1;
    uint32_t ip_h = ntohl(addr->s_addr);
    for (size_t i = 0; i < h->cidr_count; i++) {
        if ((ip_h & h->cidrs[i].mask) == h->cidrs[i].net) return 1;
    }
    return 0;
}

static void set_cloexec(int fd) {
    int f = fcntl(fd, F_GETFD);
    if (f >= 0) fcntl(fd, F_SETFD, f | FD_CLOEXEC);
}

static int send_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static void send_simple(int fd, int status, const char *ctype, const char *body, size_t blen,
                        const char *extra) {
    const char *reason = "OK";
    switch (status) {
    case 200: reason = "OK"; break;
    case 400: reason = "Bad Request"; break;
    case 401: reason = "Unauthorized"; break;
    case 403: reason = "Forbidden"; break;
    case 404: reason = "Not Found"; break;
    case 405: reason = "Method Not Allowed"; break;
    case 413: reason = "Payload Too Large"; break;
    case 500: reason = "Internal Server Error"; break;
    case 501: reason = "Not Implemented"; break;
    default: reason = "OK"; break;
    }
    char hdr[1024];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n"
                     "%s"
                     "\r\n",
                     status, reason, ctype ? ctype : "text/plain; charset=utf-8",
                     blen, extra ? extra : "");
    if (n < 0) return;
    if ((size_t)n > sizeof(hdr)) n = (int)sizeof(hdr);
    send_all(fd, hdr, (size_t)n);
    if (blen > 0 && body) send_all(fd, body, blen);
}

static const char *guess_ctype(const char *path) {
    const char *ext = strrchr(path, '.');
    if (!ext) return "application/octet-stream";
    ext++;
    if (!strcmp(ext, "html")) return "text/html; charset=utf-8";
    if (!strcmp(ext, "js")) return "application/javascript; charset=utf-8";
    if (!strcmp(ext, "css")) return "text/css; charset=utf-8";
    if (!strcmp(ext, "json")) return "application/json; charset=utf-8";
    if (!strcmp(ext, "svg")) return "image/svg+xml";
    if (!strcmp(ext, "png")) return "image/png";
    if (!strcmp(ext, "webmanifest")) return "application/manifest+json";
    if (!strcmp(ext, "txt")) return "text/plain; charset=utf-8";
    if (!strcmp(ext, "wasm")) return "application/wasm";
    return "application/octet-stream";
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + c - 'a';
    if (c >= 'A' && c <= 'F') return 10 + c - 'A';
    return -1;
}

static void url_decode(const char *in, char *out, size_t out_cap) {
    size_t o = 0;
    for (size_t i = 0; in[i] && o + 1 < out_cap; i++) {
        if (in[i] == '%' && in[i+1] && in[i+2]) {
            int hi = hexval(in[i+1]), lo = hexval(in[i+2]);
            if (hi >= 0 && lo >= 0) { out[o++] = (char)((hi << 4) | lo); i += 2; continue; }
        }
        if (in[i] == '+') { out[o++] = ' '; continue; }
        out[o++] = in[i];
    }
    out[o] = '\0';
}

static const char *find_query_param(const char *query, const char *key, char *out, size_t cap) {
    if (!query || !key) return NULL;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *eq = strchr(p, '=');
        const char *amp = strchr(p, '&');
        size_t nlen = eq ? (size_t)(eq - p) : strlen(p);
        if (nlen == klen && strncmp(p, key, klen) == 0) {
            const char *v = eq ? eq + 1 : "";
            size_t vlen = amp ? (size_t)(amp - v) : strlen(v);
            char tmp[512];
            if (vlen >= sizeof(tmp)) vlen = sizeof(tmp) - 1;
            memcpy(tmp, v, vlen); tmp[vlen] = '\0';
            url_decode(tmp, out, cap);
            return out;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return NULL;
}

static int header_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}

static const char *skip_ws(const char *s) { while (*s == ' ' || *s == '\t') s++; return s; }

static void trim_end(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\r' || s[n-1] == '\n' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
}

static int token_match(const char *token, const char *provided) {
    if (!token || !provided || !token[0]) return 0;
    size_t a = strlen(token), b = strlen(provided);
    if (a != b) return 0;
    unsigned char diff = 0;
    for (size_t i = 0; i < a; i++) diff |= (unsigned char)token[i] ^ (unsigned char)provided[i];
    return diff == 0;
}

static int cookie_has_token(const char *cookie, const char *token) {
    if (!cookie || !token) return 0;
    const char *p = cookie;
    while (*p) {
        p = skip_ws(p);
        size_t prefix_len = 0;
        if (strncmp(p, "tr_token=", 9) == 0) prefix_len = 9;
        else if (strncmp(p, "tr_direct=", 10) == 0) prefix_len = 10;
        if (prefix_len > 0) {
            p += prefix_len;
            const char *end = p;
            while (*end && *end != ';') end++;
            char val[256];
            size_t n = (size_t)(end - p);
            if (n >= sizeof(val)) n = sizeof(val) - 1;
            memcpy(val, p, n); val[n] = '\0';
            trim_end(val);
            if (token_match(token, val)) return 1;
            p = end;
        } else {
            const char *semi = strchr(p, ';');
            if (!semi) break;
            p = semi;
        }
        if (*p == ';') p++;
    }
    return 0;
}

static int req_has_valid_token(const tr_http_req *req, const char *token) {
    if (!token || !token[0]) return 1; /* no token configured => open */
    char qtok[256];
    if (find_query_param(req->query, "token", qtok, sizeof(qtok)) && token_match(token, qtok)) return 1;
    if (req->x_auth_token[0] && token_match(token, req->x_auth_token)) return 1;
    if (req->authorization[0]) {
        const char *a = req->authorization;
        if (strncasecmp(a, "Bearer ", 7) == 0) {
            a = skip_ws(a + 7);
            char b[256]; strncpy(b, a, sizeof(b)-1); b[sizeof(b)-1] = '\0'; trim_end(b);
            if (token_match(token, b)) return 1;
        }
    }
    if (cookie_has_token(req->cookie, token)) return 1;
    return 0;
}

static int read_request(int fd, tr_http_req *req, char *buf, size_t buf_cap, const char *remote_ip) {
    memset(req, 0, sizeof(*req));
    if (remote_ip) {
        strncpy(req->remote_ip, remote_ip, sizeof(req->remote_ip) - 1);
    }
    size_t used = 0;
    size_t header_end = (size_t)-1;
    while (used < buf_cap - 1u) {
        ssize_t n = recv(fd, buf + used, buf_cap - 1u - used, 0);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        used += (size_t)n;
        buf[used] = '\0';
        char *p = strstr(buf, "\r\n\r\n");
        if (p) { header_end = (size_t)(p - buf) + 4; break; }
        char *p2 = strstr(buf, "\n\n");
        if (p2) { header_end = (size_t)(p2 - buf) + 2; break; }
    }
    if (header_end == (size_t)-1) return -1;

    char *line_end = strstr(buf, "\r\n");
    if (!line_end) line_end = strchr(buf, '\n');
    if (!line_end) return -1;
    *line_end = '\0';
    char *sp1 = strchr(buf, ' ');
    if (!sp1) return -1;
    *sp1 = '\0';
    char *sp2 = strchr(sp1 + 1, ' ');
    if (!sp2) return -1;
    *sp2 = '\0';
    snprintf(req->method, sizeof(req->method), "%.7s", buf);
    char *uri = sp1 + 1;
    char *q = strchr(uri, '?');
    if (q) {
        *q = '\0';
        strncpy(req->query, q + 1, sizeof(req->query) - 1);
    }
    url_decode(uri, req->path, sizeof(req->path));
    if (req->path[0] == '\0') strcpy(req->path, "/");

    char *hp = line_end + 1;
    if (*hp == '\n') hp++;
    char *hend = buf + header_end;
    while (hp < hend) {
        char *e = strstr(hp, "\r\n");
        size_t linelen;
        if (e) { linelen = (size_t)(e - hp); e += 2; }
        else { e = strchr(hp, '\n'); if (!e) break; linelen = (size_t)(e - hp); e += 1; }
        if (linelen == 0) break;
        char line[1024];
        if (linelen >= sizeof(line)) linelen = sizeof(line) - 1;
        memcpy(line, hp, linelen); line[linelen] = '\0';
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            char *name = line;
            char *val = (char *)skip_ws(colon + 1);
            trim_end(val);
            if (strncasecmp(name, "Sec-Fetch-", 10) == 0) req->has_sec_fetch = 1;
            if (header_eq(name, "Content-Length")) {
                req->content_length = atoi(val);
            } else if (header_eq(name, "Content-Type")) {
                strncpy(req->content_type, val, sizeof(req->content_type)-1);
            } else if (header_eq(name, "Authorization")) {
                strncpy(req->authorization, val, sizeof(req->authorization)-1);
            } else if (header_eq(name, "X-Auth-Token")) {
                strncpy(req->x_auth_token, val, sizeof(req->x_auth_token)-1);
            } else if (header_eq(name, "Cookie")) {
                strncpy(req->cookie, val, sizeof(req->cookie)-1);
            } else if (header_eq(name, "Host")) {
                strncpy(req->host, val, sizeof(req->host)-1);
            } else if (header_eq(name, "Origin")) {
                strncpy(req->origin, val, sizeof(req->origin)-1);
            } else if (header_eq(name, "Sec-Fetch-Site")) {
                strncpy(req->sec_fetch_site, val, sizeof(req->sec_fetch_site)-1);
            }
        }
        hp = e;
    }

    if (req->content_length < 0) req->content_length = 0;
    if ((size_t)req->content_length > sizeof(req->body) - 1) return -2;
    size_t body_avail = 0;
    if (used > header_end) body_avail = used - header_end;
    if (body_avail > (size_t)req->content_length) body_avail = (size_t)req->content_length;
    if (body_avail > 0) memcpy(req->body, buf + header_end, body_avail);
    size_t got = body_avail;
    while (got < (size_t)req->content_length) {
        ssize_t n = recv(fd, req->body + got, (size_t)req->content_length - got, 0);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        got += (size_t)n;
    }
    req->body_len = got;
    req->body[got] = '\0';
    return 0;
}

static int path_is_safe(const char *p) {
    if (!p || p[0] != '/') return 0;
    if (strstr(p, "..")) return 0;
    for (const unsigned char *s = (const unsigned char *)p; *s; s++) {
        if (*s < 0x20) return 0;
    }
    return 1;
}

static int serve_static(int fd, const tr_http_req *req, const char *web_root, const char *extra_hdrs) {
    if (!web_root || !web_root[0]) return 0;
    char rel[512];
    strncpy(rel, req->path, sizeof(rel)-1); rel[sizeof(rel)-1] = '\0';
    if (strcmp(rel, "/") == 0) strcpy(rel, "/index.html");
    if (!path_is_safe(rel)) {
        send_simple(fd, 403, "text/plain", "forbidden", 9, NULL);
        return 1;
    }
    char full[1024];
    int n = snprintf(full, sizeof(full), "%s%s", web_root, rel);
    if (n < 0 || (size_t)n >= sizeof(full)) {
        send_simple(fd, 404, "text/plain", "not found", 9, NULL);
        return 1;
    }
    struct stat st;
    if (stat(full, &st) != 0) {
        const char *ext = strrchr(rel, '.');
        if (!ext) {
            snprintf(full, sizeof(full), "%s/index.html", web_root);
            if (stat(full, &st) != 0) { send_simple(fd, 404, "text/plain", "not found", 9, NULL); return 1; }
        } else {
            send_simple(fd, 404, "text/plain", "not found", 9, NULL);
            return 1;
        }
    }
    if (S_ISDIR(st.st_mode)) {
        char tmp[1100];
        snprintf(tmp, sizeof(tmp), "%s/index.html", full);
        strncpy(full, tmp, sizeof(full)-1); full[sizeof(full)-1] = '\0';
        if (stat(full, &st) != 0) { send_simple(fd, 404, "text/plain", "not found", 9, NULL); return 1; }
    }
    if (!S_ISREG(st.st_mode)) { send_simple(fd, 404, "text/plain", "not found", 9, NULL); return 1; }
    FILE *f = fopen(full, "rb");
    if (!f) { send_simple(fd, 404, "text/plain", "not found", 9, NULL); return 1; }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); send_simple(fd, 500, "text/plain", "error", 5, NULL); return 1; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); send_simple(fd, 500, "text/plain", "error", 5, NULL); return 1; }
    rewind(f);
    char *data = (char *)malloc((size_t)sz);
    if (!data) { fclose(f); send_simple(fd, 500, "text/plain", "oom", 3, NULL); return 1; }
    size_t rd = fread(data, 1, (size_t)sz, f);
    fclose(f);
    const char *ctype = guess_ctype(full);
    send_simple(fd, 200, ctype, data, rd, extra_hdrs);
    free(data);
    return 1;
}

static void handle_client(tr_httpd *h, int fd, const char *remote_ip) {
    struct timeval tv; tv.tv_sec = 10; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    tr_http_req *req_p = h->req_buf;
    if (!req_p || !h->read_buf || !h->resp_buf) return;
    int rr = read_request(fd, req_p, h->read_buf, TR_HTTPD_READ_BUF_CAP, remote_ip);
    if (rr == -2) { send_simple(fd, 413, "application/json", "{\"error\":\"too large\"}", 21, NULL); return; }
    if (rr != 0) { return; }

    const char *path = req_p->path;
    int is_status = (strcmp(path, "/status") == 0 || strcmp(path, "/api/status") == 0);
    int is_offer = (strcmp(path, "/offer") == 0 || strcmp(path, "/api/offer") == 0);
    int is_auth = (strcmp(path, "/api/auth") == 0);
    int is_api = (strncmp(path, "/api/", 5) == 0) || strcmp(path, "/api") == 0;

    /* P3: Host/Origin/Sec-Fetch-Site validation (after CIDR, before auth). */
    {
        struct sockaddr_in laddr;
        socklen_t llen = sizeof(laddr);
        char local_ip[64] = "127.0.0.1";
        uint16_t local_port = h->bound_port;
        if (getsockname(fd, (struct sockaddr *)&laddr, &llen) == 0 && laddr.sin_family == AF_INET) {
            inet_ntop(AF_INET, &laddr.sin_addr, local_ip, sizeof(local_ip));
            local_port = ntohs(laddr.sin_port);
        }
        char expect_host[128];
        snprintf(expect_host, sizeof(expect_host), "%s:%u", local_ip, (unsigned)local_port);
        if (req_p->host[0] == '\0' || strcmp(req_p->host, expect_host) != 0) {
            const char *body = "{\"error\":\"forbidden\",\"code\":\"bad_host\"}";
            send_simple(fd, 403, "application/json; charset=utf-8", body, strlen(body), NULL);
            return;
        }
        int is_get_head = (strcmp(req_p->method, "GET") == 0 || strcmp(req_p->method, "HEAD") == 0);
        if (req_p->sec_fetch_site[0] && strcmp(req_p->sec_fetch_site, "cross-site") == 0) {
            const char *body = "{\"error\":\"forbidden\",\"code\":\"bad_origin\"}";
            send_simple(fd, 403, "application/json; charset=utf-8", body, strlen(body), NULL);
            return;
        }
        if (!is_get_head && req_p->origin[0]) {
            char expect_origin[160];
            snprintf(expect_origin, sizeof(expect_origin), "http://%s", expect_host);
            if (strcmp(req_p->origin, expect_origin) != 0) {
                const char *body = "{\"error\":\"forbidden\",\"code\":\"bad_origin\"}";
                send_simple(fd, 403, "application/json; charset=utf-8", body, strlen(body), NULL);
                return;
            }
        }
        /* (d) Non-GET/HEAD with no Origin and no Sec-Fetch-* is a non-browser
         * client (curl/script); source IP already passed CIDR allowlist. */
    }

    /* POST /api/auth compatibility for upstream viewer token prompt (the
     * only endpoint exempt from token auth in token mode). */
    if (is_auth && strcmp(req_p->method, "POST") == 0) {
        if (!h->cfg.token || !h->cfg.token[0]) {
            const char *ok_body = "{\"ok\":true}";
            send_simple(fd, 200, "application/json; charset=utf-8", ok_body, strlen(ok_body), NULL);
            return;
        }
        char tok[256] = {0};
        const char *p = strstr(req_p->body, "\"token\"");
        if (p) {
            p = strchr(p + 7, ':');
            if (p) {
                p = strchr(p, '"');
                if (p) {
                    p++;
                    const char *e = strchr(p, '"');
                    if (e) {
                        size_t n = (size_t)(e - p);
                        if (n >= sizeof(tok)) n = sizeof(tok) - 1;
                        memcpy(tok, p, n);
                        tok[n] = '\0';
                    }
                }
            }
        }
        if (token_match(h->cfg.token, tok)) {
            char chdr[512];
            snprintf(chdr, sizeof(chdr),
                     "Set-Cookie: tr_token=%s; Path=/; HttpOnly; SameSite=Lax\r\n",
                     h->cfg.token);
            const char *ok_body = "{\"ok\":true}";
            send_simple(fd, 200, "application/json; charset=utf-8", ok_body, strlen(ok_body), chdr);
        } else {
            const char *err_body = "{\"error\":\"unauthorized\",\"authRequired\":true}";
            send_simple(fd, 401, "application/json; charset=utf-8", err_body, strlen(err_body), NULL);
        }
        return;
    }

    char cookie_hdr[512]; cookie_hdr[0] = '\0';
    if (h->cfg.token && h->cfg.token[0]) {
        char qtok[256];
        if (find_query_param(req_p->query, "token", qtok, sizeof(qtok)) && token_match(h->cfg.token, qtok)) {
            snprintf(cookie_hdr, sizeof(cookie_hdr),
                     "Set-Cookie: tr_token=%s; Path=/; HttpOnly; SameSite=Lax\r\n",
                     h->cfg.token);
        }
    }

    /* T2: in token mode every /api/ path (and /status, /offer aliases)
     * requires a valid token for any method. The only exception is
     * POST /api/auth, handled above. Unknown /api/ paths return 401
     * before 404 so callers cannot enumerate the surface. CIDR 403 is
     * handled in accept_thread and is not an auth response. */
    int protected_path = is_api || is_status || is_offer;
    if (protected_path) {
        if (!req_has_valid_token(req_p, h->cfg.token)) {
            const char *body = "{\"error\":\"unauthorized\",\"code\":\"unauthorized\",\"authRequired\":true}";
            send_simple(fd, 401, "application/json; charset=utf-8", body, strlen(body), NULL);
            return;
        }
    }

    if (is_status || is_offer || is_api) {
        char *body_buf = h->resp_buf;
        char hdr_buf[512];
        body_buf[0] = '\0'; hdr_buf[0] = '\0';
        tr_http_resp resp;
        memset(&resp, 0, sizeof(resp));
        resp.status = 404;
        resp.content_type = "application/json; charset=utf-8";
        resp.body = body_buf;
        resp.body_len = 0;
        if (h->cfg.handler) {
            h->cfg.handler(h->cfg.user, req_p, &resp, body_buf, TR_HTTPD_RESP_BUF_CAP, hdr_buf, sizeof(hdr_buf));
        } else {
            snprintf(body_buf, TR_HTTPD_RESP_BUF_CAP, "{\"error\":\"no handler\"}");
            resp.status = 500;
            resp.body = body_buf;
            resp.body_len = strlen(body_buf);
        }
        if (!resp.body) resp.body = body_buf;
        if (resp.body_len == 0 && resp.body) resp.body_len = strlen(resp.body);
        const char *extra = resp.extra_headers;
        char merged[1024];
        if (cookie_hdr[0] && (!extra || !extra[0])) {
            extra = cookie_hdr;
        } else if (cookie_hdr[0] && extra && extra[0]) {
            snprintf(merged, sizeof(merged), "%s%s", extra, cookie_hdr);
            extra = merged;
        }
        send_simple(fd, resp.status, resp.content_type, resp.body, resp.body_len, extra);
        if (resp.body_owned && resp.body) free((void *)resp.body);
        return;
    }

    if (strcmp(req_p->method, "GET") != 0 && strcmp(req_p->method, "HEAD") != 0) {
        send_simple(fd, 405, "application/json", "{\"error\":\"method not allowed\"}", 30, NULL);
        return;
    }
    if (!serve_static(fd, req_p, h->cfg.web_root, cookie_hdr[0] ? cookie_hdr : NULL)) {
        send_simple(fd, 404, "text/plain; charset=utf-8", "not found", 9, NULL);
    }
}

static void *accept_thread(void *arg) {
    tr_httpd *h = (tr_httpd *)arg;
    while (h->running) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        int cfd = accept(h->listen_fd, (struct sockaddr *)&addr, &alen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!h->running) break;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(10000);
                continue;
            }
            usleep(10000);
            continue;
        }
        set_cloexec(cfd);
        char remote_ip[64] = {0};
        inet_ntop(AF_INET, &addr.sin_addr, remote_ip, sizeof(remote_ip));
        if (!ip_allowed(h, &addr.sin_addr)) {
            /* CIDR 403 is a network-source policy decision, not an auth failure. */
            fprintf(stderr, "[tr_httpd] blocked client %s (not in allow_cidrs)\n", remote_ip);
            const char *deny = "{\"error\":\"forbidden\",\"code\":\"cidr_denied\"}";
            send_simple(cfd, 403, "application/json; charset=utf-8", deny, strlen(deny), NULL);
            close(cfd);
            continue;
        }
        handle_client(h, cfd, remote_ip);
        close(cfd);
    }
    return NULL;
}

tr_httpd *tr_httpd_create(const tr_httpd_config *cfg) {
    if (!cfg) return NULL;
    tr_httpd *h = (tr_httpd *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->cfg = *cfg;
    h->listen_fd = -1;
    if (cfg->allow_cidrs && cfg->allow_cidrs[0]) {
        if (parse_cidrs(cfg->allow_cidrs, h->cidrs, TR_MAX_CIDRS, &h->cidr_count) != 0) {
            fprintf(stderr, "[tr_httpd] invalid allow_cidrs: %s\n", cfg->allow_cidrs);
            free(h);
            return NULL;
        }
    }
    h->req_buf = (tr_http_req *)calloc(1, sizeof(*h->req_buf));
    h->read_buf = (char *)malloc(TR_HTTPD_READ_BUF_CAP);
    h->resp_buf = (char *)malloc(TR_HTTPD_RESP_BUF_CAP);
    if (!h->req_buf || !h->read_buf || !h->resp_buf) {
        free(h->req_buf);
        free(h->read_buf);
        free(h->resp_buf);
        free(h);
        return NULL;
    }
    return h;
}

int tr_httpd_start(tr_httpd *h) {
    if (!h) return -1;
    h->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (h->listen_fd < 0) { perror("socket"); return -1; }
    int one = 1;
    setsockopt(h->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    /* Deliberately omit SO_REUSEPORT so two hosts on the same port fail fast
     * instead of silently splitting HTTP requests. */
    set_cloexec(h->listen_fd);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(h->cfg.port);
    if (h->cfg.bind_addr && h->cfg.bind_addr[0]) {
        if (inet_pton(AF_INET, h->cfg.bind_addr, &addr.sin_addr) != 1) {
            fprintf(stderr, "[tr_httpd] invalid bind_addr: %s\n", h->cfg.bind_addr);
            close(h->listen_fd);
            h->listen_fd = -1;
            return -1;
        }
    } else {
        /* Empty bind_addr means explicit wildcard (caller guard applies). */
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (bind(h->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("bind");
        close(h->listen_fd); h->listen_fd = -1; return -1;
    }
    if (listen(h->listen_fd, 16) != 0) {
        perror("listen");
        close(h->listen_fd); h->listen_fd = -1; return -1;
    }
    struct sockaddr_in bound; socklen_t bl = sizeof(bound);
    if (getsockname(h->listen_fd, (struct sockaddr *)&bound, &bl) == 0)
        h->bound_port = ntohs(bound.sin_port);
    else
        h->bound_port = h->cfg.port;

    struct timeval tv; tv.tv_sec = 1; tv.tv_usec = 0;
    setsockopt(h->listen_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    h->running = 1;
    if (pthread_create(&h->thread, NULL, accept_thread, h) != 0) {
        h->running = 0;
        close(h->listen_fd); h->listen_fd = -1;
        return -1;
    }
    return 0;
}

void tr_httpd_stop(tr_httpd *h) {
    if (!h) return;
    h->running = 0;
    if (h->listen_fd >= 0) {
        shutdown(h->listen_fd, SHUT_RDWR);
        close(h->listen_fd);
        h->listen_fd = -1;
    }
    pthread_join(h->thread, NULL);
}

void tr_httpd_destroy(tr_httpd *h) {
    if (!h) return;
    if (h->running) tr_httpd_stop(h);
    free(h->req_buf);
    free(h->read_buf);
    free(h->resp_buf);
    free(h);
}

uint16_t tr_httpd_port(tr_httpd *h) { return h ? h->bound_port : 0; }
