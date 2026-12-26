/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#define _GNU_SOURCE
#include "host/httpd.h"

#undef NDEBUG
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_format_set_cookie(void) {
    char buf[512];

    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "abc123", 2592000u, 0) == 0);
    assert(strcmp(buf, "Set-Cookie: tr_token=abc123; Path=/; HttpOnly; SameSite=Lax; Max-Age=2592000\r\n") == 0);

    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "abc123", 0u, 0) == 0);
    assert(strcmp(buf, "Set-Cookie: tr_token=abc123; Path=/; HttpOnly; SameSite=Lax\r\n") == 0);

    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "abc123", 3600u, 1) == 0);
    assert(strcmp(buf, "Set-Cookie: tr_token=abc123; Path=/; HttpOnly; SameSite=Lax; Max-Age=3600; Secure\r\n") == 0);

    /* Reject header/cookie injection characters and truncation. */
    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "bad;Max-Age=1", 60u, 0) != 0);
    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "bad\r\nX: 1", 60u, 0) != 0);
    assert(tr_httpd_format_set_cookie(buf, sizeof(buf), "", 60u, 0) != 0);
    assert(tr_httpd_format_set_cookie(buf, 16, "abc123", 60u, 0) != 0);
}

static void test_escape_inline_json(void) {
    const char *raw = "{\"name\":\"a</script>&<!--b\xe2\x80\xa8\xe2\x80\xa9\"}";
    int need = tr_httpd_escape_inline_json(raw, strlen(raw), NULL, 0);
    assert(need > (int)strlen(raw));

    char out[256];
    assert(tr_httpd_escape_inline_json(raw, strlen(raw), out, sizeof(out)) == need);
    assert(strstr(out, "</script>") == NULL);
    assert(strstr(out, "<!--") == NULL);
    assert(strstr(out, "\\u003c/script\\u003e\\u0026\\u003c!--b\\u2028\\u2029") != NULL);
    /* Undersized output fails closed. */
    assert(tr_httpd_escape_inline_json(raw, strlen(raw), out, 8) < 0);
}

static void test_token_file_persistence_and_guards(void) {
    char tmpl[] = "/tmp/tr-auth-cookie-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/sub/token", dir);

    char tok1[64] = {0};
    int created = 0;
    assert(tr_httpd_token_file_load_or_create(path, tok1, sizeof(tok1), &created) == 0);
    assert(created == 1);
    assert(strlen(tok1) == 32);

    struct stat st;
    assert(lstat(path, &st) == 0);
    assert(S_ISREG(st.st_mode));
    assert((st.st_mode & 0777) == 0600);

    /* Reload yields identical persisted token. */
    char tok2[64] = {0};
    created = 1;
    assert(tr_httpd_token_file_load_or_create(path, tok2, sizeof(tok2), &created) == 0);
    assert(created == 0);
    assert(strcmp(tok1, tok2) == 0);

    /* Group/world readable token file MUST be rejected. */
    assert(chmod(path, 0644) == 0);
    assert(tr_httpd_token_file_load_or_create(path, tok2, sizeof(tok2), NULL) != 0);
    assert(chmod(path, 0600) == 0);
    assert(tr_httpd_token_file_load_or_create(path, tok2, sizeof(tok2), NULL) == 0);

    /* Symlinked token file MUST be rejected. */
    char outside[512];
    snprintf(outside, sizeof(outside), "%s/outside.tok", dir);
    int fd = open(outside, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, tok1, 32) == 32);
    close(fd);
    assert(unlink(path) == 0);
    assert(symlink(outside, path) == 0);
    assert(tr_httpd_token_file_load_or_create(path, tok2, sizeof(tok2), NULL) != 0);

    /* Invalid content MUST be rejected. */
    assert(unlink(path) == 0);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);
    assert(write(fd, "not-a-valid-hex32-token\n", 24) == 24);
    close(fd);
    assert(tr_httpd_token_file_load_or_create(path, tok2, sizeof(tok2), NULL) != 0);

    (void)unlink(path);
    (void)unlink(outside);
    char subdir[512];
    snprintf(subdir, sizeof(subdir), "%s/sub", dir);
    (void)rmdir(subdir);
    (void)rmdir(dir);
}

static void test_one_time_tickets(void) {
    tr_httpd_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.bind_addr = "127.0.0.1";
    cfg.port = 0;
    cfg.token = "0123456789abcdef0123456789abcdef";
    cfg.cookie_ttl_sec = TR_HTTPD_DEFAULT_COOKIE_TTL_SEC;

    tr_httpd *h = tr_httpd_create(&cfg);
    assert(h != NULL);

    char k1[64] = {0};
    assert(tr_httpd_mint_ticket(h, k1, sizeof(k1), 60u) == 0);
    assert(strlen(k1) == 32);

    /* Wrong key rejected. */
    assert(tr_httpd_consume_ticket(h, "00000000000000000000000000000000") == 0);
    assert(tr_httpd_consume_ticket(h, "short") == 0);

    /* Valid key consumed exactly once; immediate replay fails. */
    assert(tr_httpd_consume_ticket(h, k1) == 1);
    assert(tr_httpd_consume_ticket(h, k1) == 0);

    /* Expired ticket (ttl=0) fails. */
    char kexp[64] = {0};
    assert(tr_httpd_mint_ticket(h, kexp, sizeof(kexp), 0u) == 0);
    assert(tr_httpd_consume_ticket(h, kexp) == 0);

    /* Ring wrap (>16 tickets) keeps most recent ticket valid. */
    char keys[20][64];
    for (int i = 0; i < 20; i++) {
        assert(tr_httpd_mint_ticket(h, keys[i], sizeof(keys[i]), 60u) == 0);
    }
    assert(tr_httpd_consume_ticket(h, keys[19]) == 1);
    assert(tr_httpd_consume_ticket(h, keys[19]) == 0);

    tr_httpd_destroy(h);
}

int main(void) {
    test_format_set_cookie();
    test_escape_inline_json();
    test_token_file_persistence_and_guards();
    test_one_time_tickets();
    printf("test_auth_cookie: PASS\n");
    return 0;
}
