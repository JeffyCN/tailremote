/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#ifndef TR_CLIPBOARD_H
#define TR_CLIPBOARD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* X11 CLIPBOARD sync for the Linux host.
 *
 * A dedicated worker thread owns its own Display connection and:
 *  - holds the X11 CLIPBOARD selection on behalf of the host (answers
 *    SelectionRequest for UTF8_STRING, "text/plain;charset=UTF-8" and
 *    STRING with a latin-1 fallback);
 *  - watches for other clients taking the CLIPBOARD (polled owner change,
 *    non-blocking) and reads their content via XConvertSelection with a
 *    timeout, so the host never blocks;
 *  - bumps an internal version counter on every clipboard change.
 *
 * The HTTP thread never touches Xlib: get/set talk to the worker through a
 * locked cache plus a command pipe with an ack deadline.
 */

/* Start the clipboard worker on the given X display (e.g. ":97").
 * Returns 0 when the worker thread started (it opens the Display
 * asynchronously; use tr_clipboard_supported() for the live state),
 * -1 on a thread/pipe error. A missing X display is not fatal for the
 * host: the routes then report supported=false. */
int tr_clipboard_start(const char *display_name);

/* Stop the worker and free state. Safe to call when not started. */
void tr_clipboard_stop(void);

/* 1 when the worker could open the X display, 0 otherwise. */
int tr_clipboard_supported(void);

/* Copy the cached CLIPBOARD text (UTF-8, NUL-terminated) into out.
 * Returns 0 on success and stores the current version in *version,
 * -1 when clipboard support is unavailable. Never blocks on X. */
int tr_clipboard_get(char *out, size_t cap, uint64_t *version);

/* Take the X11 CLIPBOARD ownership with the given UTF-8 text and update
 * the cache (version +1). Returns 0 on success, -1 when unsupported,
 * timed out or the X server refused ownership. */
int tr_clipboard_set_text(const char *utf8, size_t len);

/* Snapshot current clipboard state. If out_text is non-NULL, *out_text gets a
 * malloc'd NUL-terminated copy (caller frees) on success. content_kind:
 * 0=none, 1=text, 2=non_text. Returns 0 when supported, -1 otherwise. */
int tr_clipboard_snapshot(char **out_text, size_t *out_len, uint64_t *version, int *content_kind);

/* Extract a JSON string field with escape decoding (\n \r \t \" \\ and
 * \uXXXX including surrogate pairs). Returns 0 on success, -1 when the
 * key is missing or not a string value. */
int tr_clipboard_json_get_string(const char *json, const char *key,
                                 char *out, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
