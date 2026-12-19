/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * x11_text - Chinese/Unicode text injection and rich key injection over XTest.
 *
 * Two entry points back the datachannel messages:
 *   - x11_text_send_text(): UTF-8 payload from {type:"text"} messages.
 *     Each Unicode code point is mapped to an X11 keysym (0x01000000+cp for
 *     anything outside Latin-1) and typed through a keycode remapping trick:
 *     pick a spare keycode, XChangeKeyboardMapping it to the target keysym,
 *     XTest press/release, restore the original mapping.
 *   - x11_text_key(): {type:"key"} events (action/code/modifiers/repeat).
 *     Maps KeyboardEvent.code to an X11 keysym, resolves the keycode with
 *     XKeysymToKeycode, remaps when the keysym has no keycode, presses the
 *     modifier keycodes implied by the modifier bits before the key and
 *     releases them afterwards. Down/up are symmetric.
 *
 * No input-method framework is involved: this path types finished text
 * directly onto whatever window holds the X input focus.
 */
#ifndef X11_TEXT_H
#define X11_TEXT_H

#include <stddef.h>

typedef struct x11_text x11_text;

/* Open a private display connection for injection. NULL on failure. */
/* Hide the X pointer on a display we own: the viewer draws its own
 * cursor, and the captured desktop would show a second one. */
void x11_hide_pointer(const char *display_name);

x11_text *x11_text_open(const char *display_name);
void x11_text_close(x11_text *x);

/* Type a UTF-8 string as keysym presses. Returns 0 on success (or partial
 * success with unmapped characters skipped), -1 on hard failure. */
int x11_text_send_text(x11_text *x, const char *utf8, size_t len);

/*
 * Inject a web key event.
 *   action    "down" or "up"
 *   code      KeyboardEvent.code, e.g. "KeyA", "Backspace", "ShiftLeft"
 *   modifiers bit 1=shift 2=ctrl 4=alt 8=meta (16=capslock, ignored here)
 *   repeat    1 for auto-repeat: only downs are injected, ups are ignored
 * Returns 0 on success, -1 on failure (unknown code, no display...).
 */
int x11_text_key(x11_text *x, const char *action, const char *code,
                 unsigned int modifiers, int repeat);

/* Release any modifier keys still held by this injector (session cleanup). */
void x11_text_release_all_modifiers(x11_text *x);

#endif /* X11_TEXT_H */
