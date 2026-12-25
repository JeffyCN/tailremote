/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
/*
 * x11_text - Unicode text and rich key injection over XTest (no IME).
 *
 * Text path: decode UTF-8 to code points, map each to an X11 keysym
 * (Latin-1 and ASCII map directly; everything else uses the Unicode
 * keysym range 0x01000000+cp), find or borrow keycodes, then XTest
 * press/release. Keycodes for keysyms missing from the server map are
 * borrowed from an empty-keycode bank via XChangeKeyboardMapping.
 *
 * Delivery-settle rule (measured on Xvfb, see the delivery protocol notes): XTEST presses
 * reach clients later than keyboard-mapping events, so a client that
 * computes the keysym from its own (refreshed) cache sees the wrong or a
 * stale keysym unless the injection settles around the presses:
 *   map rows -> XSync -> ~30 ms -> presses -> XFlush -> ~30 ms -> restore
 * This ordering is what makes the receiving window decode the right keysym.
 *
 * Key path: KeyboardEvent.code -> keysym -> keycode (XKeysymToKeycode),
 * remapping when the keysym has no keycode. Modifier bits are pressed
 * before the key and released after; down/up are symmetric; auto-repeat
 * injects only downs.
 *
 * ASCII only (project rule); see the delivery protocol notes for the protocol fact table.
 */
#define _GNU_SOURCE
#include "x11_text.h"

#include <X11/extensions/Xfixes.h>

#include <X11/Xlib.h>
#include <X11/keysym.h>

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* libXtst prototypes (xtst-dev headers may be absent on build hosts) */
extern int XTestFakeKeyEvent(Display *dpy, unsigned int keycode, Bool is_press,
                             unsigned long delay);

/* Unicode keysym base: keysym 0x01000000+cp represents Unicode cp directly. */
#define X11_UTF32_KEYSYM_BASE 0x01000000u

/* KeyboardEvent modifier bits (web/input.js). */
#define MOD_SHIFT 1u
#define MOD_CTRL 2u
#define MOD_ALT 4u
#define MOD_META 8u
#define MOD_COUNT 4u

/* Settle gap around presses over remapped keycodes (see header comment). */
#define SETTLE_US 30000

typedef struct {
    const char *name;
    KeySym sym;
    unsigned int bit; /* 0 for non-modifier entries */
} code_entry_t;

/* Named keys (KeyboardEvent.code -> keysym). Letters/digits handled after. */
static const code_entry_t g_codes[] = {
    {"Escape", XK_Escape, 0},        {"Enter", XK_Return, 0},
    {"Return", XK_Return, 0},        {"Tab", XK_Tab, 0},
    {"Backspace", XK_BackSpace, 0},  {"Space", XK_space, 0},
    {"Minus", XK_minus, 0},          {"Equal", XK_equal, 0},
    {"BracketLeft", XK_bracketleft, 0}, {"BracketRight", XK_bracketright, 0},
    {"Backslash", XK_backslash, 0},  {"Semicolon", XK_semicolon, 0},
    {"Quote", XK_apostrophe, 0},     {"Backquote", XK_grave, 0},
    {"Comma", XK_comma, 0},          {"Period", XK_period, 0},
    {"Slash", XK_slash, 0},
    {"ArrowLeft", XK_Left, 0},       {"ArrowUp", XK_Up, 0},
    {"ArrowRight", XK_Right, 0},     {"ArrowDown", XK_Down, 0},
    {"Home", XK_Home, 0},            {"End", XK_End, 0},
    {"PageUp", XK_Prior, 0},         {"PageDown", XK_Next, 0},
    {"Insert", XK_Insert, 0},        {"Delete", XK_Delete, 0},
    {"CapsLock", XK_Caps_Lock, 0},
    {"ShiftLeft", XK_Shift_L, MOD_SHIFT},   {"ShiftRight", XK_Shift_R, MOD_SHIFT},
    {"ControlLeft", XK_Control_L, MOD_CTRL}, {"ControlRight", XK_Control_R, MOD_CTRL},
    {"AltLeft", XK_Alt_L, MOD_ALT},         {"AltRight", XK_Alt_R, MOD_ALT},
    {"MetaLeft", XK_Meta_L, MOD_META},      {"MetaRight", XK_Meta_R, MOD_META},
    {"F1", XK_F1, 0},   {"F2", XK_F2, 0},   {"F3", XK_F3, 0},   {"F4", XK_F4, 0},
    {"F5", XK_F5, 0},   {"F6", XK_F6, 0},   {"F7", XK_F7, 0},   {"F8", XK_F8, 0},
    {"F9", XK_F9, 0},   {"F10", XK_F10, 0}, {"F11", XK_F11, 0}, {"F12", XK_F12, 0},
    {"Numpad0", XK_KP_0, 0},         {"Numpad1", XK_KP_1, 0},
    {"Numpad2", XK_KP_2, 0},         {"Numpad3", XK_KP_3, 0},
    {"Numpad4", XK_KP_4, 0},         {"Numpad5", XK_KP_5, 0},
    {"Numpad6", XK_KP_6, 0},         {"Numpad7", XK_KP_7, 0},
    {"Numpad8", XK_KP_8, 0},         {"Numpad9", XK_KP_9, 0},
    {"NumpadEnter", XK_KP_Enter, 0}, {"NumpadAdd", XK_KP_Add, 0},
    {"NumpadSubtract", XK_KP_Subtract, 0}, {"NumpadMultiply", XK_KP_Multiply, 0},
    {"NumpadDivide", XK_KP_Divide, 0}, {"NumpadDecimal", XK_KP_Decimal, 0},
    {NULL, 0, 0},
};

#define SPARE_BANK_MAX 24

struct x11_text {
    pthread_mutex_t mu;
    Display *dpy;
    int min_kc, max_kc, kc_width;
    KeySym *orig_map;        /* snapshot of the whole keyboard map */
    KeySym *spare_row;       /* scratch row for remapping */
    int bank[SPARE_BANK_MAX];   /* empty keycodes available for borrowing */
    int bank_n;
    unsigned int mod_kc[MOD_COUNT];
    KeyCode *modmap_kcs;     /* keycodes referenced by the X modifier map */
    int modmap_n;
    unsigned int mod_held;   /* modifier bits currently auto-pressed by us */
};

/* ---------- UTF-8 decode: returns bytes consumed, 0 on invalid ---------- */
static size_t utf8_step(const char *s, size_t len, uint32_t *cp_out) {
    const unsigned char *u = (const unsigned char *)s;
    uint32_t cp;
    size_t n;
    if (len == 0) return 0;
    if (u[0] < 0x80) { *cp_out = u[0]; return 1; }
    if ((u[0] & 0xE0) == 0xC0) { cp = u[0] & 0x1F; n = 2; }
    else if ((u[0] & 0xF0) == 0xE0) { cp = u[0] & 0x0F; n = 3; }
    else if ((u[0] & 0xF8) == 0xF0) { cp = u[0] & 0x07; n = 4; }
    else return 0;
    if (len < n) return 0;
    for (size_t i = 1; i < n; i++) {
        if ((u[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (u[i] & 0x3F);
    }
    if (n == 2 && cp < 0x80) return 0;
    if (n == 3 && cp < 0x800) return 0;
    if (n == 4 && cp < 0x10000) return 0;
    if (cp > 0x10FFFF) return 0;
    if (cp >= 0xD800 && cp <= 0xDFFF) return 0; /* surrogates are invalid UTF-8 */
    *cp_out = cp;
    return n;
}

/* Code point -> keysym. 0 when the code point cannot be typed. */
static KeySym keysym_for_cp(uint32_t cp) {
    if (cp == '\n' || cp == '\r') return XK_Return;
    if (cp == '\t') return XK_Tab;
    if (cp >= 0x20 && cp <= 0x7E) return cp;       /* ASCII prints as-is */
    if (cp >= 0xA0 && cp <= 0xFF) return cp;       /* Latin-1 */
    if (cp >= 0x100 && cp <= 0x10FFFF) return X11_UTF32_KEYSYM_BASE + cp;
    return 0; /* C0 controls and friends are not typeable here */
}

static int is_modifier_keysym(KeySym ks) {
    return ks >= XK_Shift_L && ks <= XK_Hyper_R;
}

static int fake_key(x11_text *x, int kc, int down) {
    return XTestFakeKeyEvent(x->dpy, (unsigned int)kc, down ? True : False,
                             CurrentTime) == 0 ? -1 : 0;
}

/* Press every bit in mods not already held. */
static int press_modifiers(x11_text *x, unsigned int mods) {
    for (unsigned int b = 0; b < MOD_COUNT; b++) {
        unsigned int bit = 1u << b;
        if (!(mods & bit) || (x->mod_held & bit)) continue;
        if (x->mod_kc[b] == 0) continue;
        if (fake_key(x, (int)x->mod_kc[b], 1) != 0) return -1;
        x->mod_held |= bit;
    }
    return 0;
}

/* Release every held bit not in mods. */
static int release_modifiers(x11_text *x, unsigned int mods) {
    for (unsigned int b = 0; b < MOD_COUNT; b++) {
        unsigned int bit = 1u << b;
        if (!(x->mod_held & bit) || (mods & bit)) continue;
        if (x->mod_kc[b] == 0) continue;
        if (fake_key(x, (int)x->mod_kc[b], 0) != 0) return -1;
        x->mod_held &= ~bit;
    }
    return 0;
}

/*
 * Resolve keysym to keycode; sets *need_shift when the keysym lives in the
 * shifted column. Returns keycode, or 0 when the keysym has no usable
 * keycode in the current map (caller borrows from the bank).
 */
static int keycode_for_keysym(x11_text *x, KeySym ks, int *need_shift) {
    *need_shift = 0;
    KeyCode kc = XKeysymToKeycode(x->dpy, ks);
    if (kc == 0) return 0;
    if (is_modifier_keysym(ks)) return (int)kc; /* modifiers: column is irrelevant */
    int col = -1;
    if (x->orig_map && (int)kc >= x->min_kc && (int)kc <= x->max_kc && x->kc_width > 0) {
        const KeySym *row = &x->orig_map[((int)kc - x->min_kc) * x->kc_width];
        for (int c = 0; c < x->kc_width; c++) {
            if (row[c] == ks) { col = c; break; }
        }
    } else {
        int cols = 0;
        KeySym *row = XGetKeyboardMapping(x->dpy, (KeyCode)kc, 1, &cols);
        if (!row || cols <= 0) {
            if (row) XFree(row);
            return 0;
        }
        for (int c = 0; c < cols; c++) {
            if (row[c] == ks) { col = c; break; }
        }
        XFree(row);
    }
    if (col == 0) return (int)kc;
    if (col == 1) { *need_shift = 1; return (int)kc; }
    /* col >= 2 means AltGr-class layout magic; col == -1 means a stale
     * client-side answer: both are "not directly typeable". */
    return 0;
}

/* Map keysym ks onto bank slot i (col0=ks, rest NoSymbol). */
static int bank_map(x11_text *x, int i, KeySym ks) {
    if (i < 0 || i >= x->bank_n) return -1;
    for (int c = 0; c < x->kc_width; c++) x->spare_row[c] = (c == 0) ? ks : NoSymbol;
    XChangeKeyboardMapping(x->dpy, x->bank[i], x->kc_width, x->spare_row, 1);
    return x->bank[i];
}

/* Put the original (empty) rows back for slots [from, to). */
static void bank_restore(x11_text *x, int from, int to) {
    for (int i = from; i < to && i < x->bank_n; i++) {
        KeySym *row = x->orig_map + (size_t)(x->bank[i] - x->min_kc) * (size_t)x->kc_width;
        XChangeKeyboardMapping(x->dpy, x->bank[i], x->kc_width, row, 1);
    }
}

/* ---------- public API ---------- */

x11_text *x11_text_open(const char *display_name) {
    Display *dpy = XOpenDisplay(display_name);
    if (!dpy) return NULL;
    x11_text *x = calloc(1, sizeof(*x));
    if (!x) { XCloseDisplay(dpy); return NULL; }
    pthread_mutex_init(&x->mu, NULL);
    x->dpy = dpy;
    /* Xlib Status convention: nonzero on success */
    if (XDisplayKeycodes(dpy, &x->min_kc, &x->max_kc) == 0) {
        pthread_mutex_destroy(&x->mu);
        free(x);
        XCloseDisplay(dpy);
        return NULL;
    }
    x->orig_map = XGetKeyboardMapping(dpy, (KeyCode)x->min_kc,
                                      (unsigned int)(x->max_kc - x->min_kc + 1),
                                      &x->kc_width);
    if (!x->orig_map || x->kc_width <= 0) {
        if (x->orig_map) XFree(x->orig_map);
        pthread_mutex_destroy(&x->mu);
        free(x);
        XCloseDisplay(dpy);
        return NULL;
    }
    x->spare_row = calloc((size_t)x->kc_width, sizeof(KeySym));
    if (!x->spare_row) {
        XFree(x->orig_map);
        pthread_mutex_destroy(&x->mu);
        free(x);
        XCloseDisplay(dpy);
        return NULL;
    }
    /* collect the modifier map once: borrowed keycodes must not collide */
    {
        XModifierKeymap *mm = XGetModifierMapping(dpy);
        if (mm && mm->max_keypermod > 0) {
            int n = mm->max_keypermod * 8;
            x->modmap_kcs = calloc((size_t)n, sizeof(KeyCode));
            if (x->modmap_kcs) {
                for (int i = 0; i < n; i++) x->modmap_kcs[i] = mm->modifiermap[i];
                x->modmap_n = n;
            }
        }
        if (mm) XFreeModifiermap(mm);
    }
    /* fill the borrow bank with empty rows the modifier map does not use */
    for (int kc = x->max_kc; kc >= x->min_kc && x->bank_n < SPARE_BANK_MAX; kc--) {
        const KeySym *row = x->orig_map + (size_t)(kc - x->min_kc) * (size_t)x->kc_width;
        int empty = 1;
        for (int c = 0; c < x->kc_width; c++)
            if (row[c] != NoSymbol) { empty = 0; break; }
        if (!empty) continue;
        int is_mod = 0;
        for (int i = 0; i < x->modmap_n; i++)
            if (x->modmap_kcs[i] == (KeyCode)kc) { is_mod = 1; break; }
        if (is_mod) continue;
        x->bank[x->bank_n++] = kc;
    }
    static const KeySym mod_syms[MOD_COUNT] = {XK_Shift_L, XK_Control_L, XK_Alt_L, XK_Meta_L};
    for (unsigned int b = 0; b < MOD_COUNT; b++)
        x->mod_kc[b] = XKeysymToKeycode(dpy, mod_syms[b]);
    return x;
}

void x11_text_close(x11_text *x) {
    if (!x) return;
    pthread_mutex_lock(&x->mu);
    (void)release_modifiers(x, 0);
    XFlush(x->dpy);
    if (x->orig_map) XFree(x->orig_map);
    free(x->spare_row);
    free(x->modmap_kcs);
    XCloseDisplay(x->dpy);
    pthread_mutex_unlock(&x->mu);
    pthread_mutex_destroy(&x->mu);
    free(x);
}

/* One injection pass over entries[start..start+count). Entries carry
 * keycode 0 when the keysym must be borrowed from the bank; the pass
 * assigns one bank slot per distinct borrowed keysym, maps all rows,
 * settles, presses in order, settles and restores. */
static int inject_pass(x11_text *x, KeySym *ks, int *kc, int *shift, size_t start, size_t count) {
    int nslots = 0;
    for (size_t i = 0; i < count; i++) {
        if (kc[start + i] != 0) continue;
        int dup = -1;
        for (size_t j = 0; j < i; j++)
            if (ks[start + j] == ks[start + i] && kc[start + j] != 0) { dup = (int)j; break; }
        if (dup >= 0) { kc[start + i] = kc[start + dup]; continue; }
        if (nslots >= x->bank_n) return -1; /* caller sized the pass to fit */
        int slot = nslots++;
        int real = bank_map(x, slot, ks[start + i]);
        if (real < 0) return -1;
        kc[start + i] = real;
    }
    if (nslots > 0) {
        XSync(x->dpy, False);
        usleep(SETTLE_US);
    }
    for (size_t i = 0; i < count; i++) {
        int rc = 0;
        if (shift[start + i]) rc |= press_modifiers(x, MOD_SHIFT);
        rc |= fake_key(x, kc[start + i], 1);
        rc |= fake_key(x, kc[start + i], 0);
        if (shift[start + i]) rc |= release_modifiers(x, 0);
        if (rc != 0) return -1;
    }
    if (nslots > 0) {
        XFlush(x->dpy);
        usleep(SETTLE_US);
        bank_restore(x, 0, nslots);
        XSync(x->dpy, False);
    } else {
        XFlush(x->dpy);
    }
    return 0;
}

int x11_text_send_text(x11_text *x, const char *utf8, size_t len) {
    if (!x || !utf8 || len == 0) return -1;
    pthread_mutex_lock(&x->mu);
    /* plan: one entry per typeable code point */
    size_t cap = len + 4;
    KeySym *ks = calloc(cap, sizeof(KeySym));
    int *kc = calloc(cap, sizeof(int));
    int *shift = calloc(cap, sizeof(int));
    if (!ks || !kc || !shift) {
        free(ks); free(kc); free(shift);
        pthread_mutex_unlock(&x->mu);
        return -1;
    }
    size_t n = 0;
    size_t i = 0;
    while (i < len && n < cap) {
        uint32_t cp = 0;
        size_t used = utf8_step(utf8 + i, len - i, &cp);
        if (used == 0) { i++; continue; } /* skip invalid byte */
        i += used;
        /* Avoid double Return on Windows/mobile CRLF sequences. */
        if (cp == '\r' && i < len && utf8[i] == '\n') continue;
        KeySym sym = keysym_for_cp(cp);
        if (sym == 0) continue;
        int need_shift = 0;
        int k = keycode_for_keysym(x, sym, &need_shift);
        ks[n] = sym;
        kc[n] = k; /* 0: borrow from the bank at inject time */
        shift[n] = need_shift;
        n++;
    }
    int rc = 0;
    size_t start = 0;
    while (start < n && rc == 0) {
        /* a pass handles as many entries as the bank can serve */
        size_t count = 0;
        int slots_needed = 0;
        while (start + count < n) {
            size_t idx = start + count;
            if (kc[idx] == 0) {
                int dup = -1;
                for (size_t j = start; j < idx; j++)
                    if (ks[j] == ks[idx]) { dup = (int)j; break; }
                if (dup < 0) {
                    if (slots_needed >= x->bank_n) break;
                    slots_needed++;
                }
            }
            count++;
        }
        if (count == 0) count = 1; /* progress guarantee */
        rc = inject_pass(x, ks, kc, shift, start, count);
        start += count;
    }
    free(ks); free(kc); free(shift);
    pthread_mutex_unlock(&x->mu);
    return rc;
}

void x11_text_release_all_modifiers(x11_text *x) {
    if (!x) return;
    pthread_mutex_lock(&x->mu);
    (void)release_modifiers(x, 0);
    XFlush(x->dpy);
    pthread_mutex_unlock(&x->mu);
}

int x11_text_key(x11_text *x, const char *action, const char *code,
                 unsigned int modifiers, int repeat) {
    if (!x || !action || !code || !code[0]) return -1;
    int down = strcmp(action, "down") == 0;
    int up = strcmp(action, "up") == 0;
    if (!down && !up) return -1;
    if (repeat && up) return 0; /* auto-repeat sends only downs */

    pthread_mutex_lock(&x->mu);

    int rc = 0;
    KeySym ks = 0;
    unsigned int mod_bit = 0;
    for (const code_entry_t *e = g_codes; e->name; e++) {
        if (strcmp(code, e->name) == 0) { ks = e->sym; mod_bit = e->bit; break; }
    }
    if (ks == 0) {
        if (strncmp(code, "Key", 3) == 0 && code[3] >= 'A' && code[3] <= 'Z' && code[4] == '\0') {
            ks = (KeySym)(code[3] - 'A' + 'a');
        } else if (strncmp(code, "Digit", 5) == 0 && code[5] >= '0' && code[5] <= '9' && code[6] == '\0') {
            ks = (KeySym)code[5];
        } else {
            pthread_mutex_unlock(&x->mu);
            return -1;
        }
    }

    int need_shift = 0;
    int kc = keycode_for_keysym(x, ks, &need_shift);
    int borrowed = 0;
    if (kc == 0) {
        /* borrow bank slot 0 for this single keysym, with settle gaps */
        if (x->bank_n < 1) { pthread_mutex_unlock(&x->mu); return -1; }
        if (bank_map(x, 0, ks) < 0) { pthread_mutex_unlock(&x->mu); return -1; }
        kc = x->bank[0];
        borrowed = 1;
        XSync(x->dpy, False);
        usleep(SETTLE_US);
    }

    if (down) {
        if (mod_bit) {
            /* explicit modifier key event: press directly and latch */
            if (!(x->mod_held & mod_bit)) {
                rc |= fake_key(x, kc, 1);
                x->mod_held |= mod_bit;
            }
        } else {
            /* T4: reconcile to the event's declared modifier state first so a
             * lost modifier-up (or stale latch) cannot leak into this key. */
            rc |= release_modifiers(x, modifiers);
            rc |= press_modifiers(x, modifiers);
            rc |= fake_key(x, kc, 1);
        }
    } else {
        if (mod_bit) {
            rc |= fake_key(x, kc, 0);
            x->mod_held &= ~mod_bit;
        } else {
            rc |= fake_key(x, kc, 0);
            rc |= release_modifiers(x, modifiers);
        }
    }
    /* flush now: without this the release sits in the output buffer until a
     * chance round trip, and the server autorepeats the stuck key */
    XFlush(x->dpy);
    if (borrowed) {
        usleep(SETTLE_US);
        bank_restore(x, 0, 1);
        XSync(x->dpy, False);
    }
    pthread_mutex_unlock(&x->mu);
    return rc ? -1 : 0;
}

void x11_hide_pointer(const char *display_name) {
    Display *d = XOpenDisplay(display_name);
    if (!d) return;
    int ev = 0, err = 0;
    if (XFixesQueryExtension(d, &ev, &err)) {
        XFixesHideCursor(d, DefaultRootWindow(d));
        XSync(d, False);
    }
    XCloseDisplay(d);
}
