/* Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com> */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MINIQR_VERSION_MAX 10
#define MINIQR_MAX_DATA_LEN 271
#define MINIQR_MAX_SIZE (MINIQR_VERSION_MAX * 4 + 17) /* 57 */
#define MINIQR_BUF_LEN (((MINIQR_MAX_SIZE * MINIQR_MAX_SIZE + 7) / 8) + 1) /* 408 */

/* Encodes UTF-8/byte payload `data` (`len` bytes) into `outBuf` (size MINIQR_BUF_LEN).
 * Uses Byte mode, Versions 1..10, minimum ECC-L with automatic ECC boost within the
 * selected version, and ISO/IEC 18004 automatic mask selection.
 * Returns true on success, false if payload exceeds Version 10 ECC-L capacity (271 bytes)
 * or arguments are invalid. */
bool miniqr_encode(const uint8_t *data, size_t len, uint8_t outBuf[MINIQR_BUF_LEN]);

/* Returns module dimension (21..57), or 0 if invalid/empty. */
int miniqr_getSize(const uint8_t buf[MINIQR_BUF_LEN]);

/* Returns true if module (x, y) is dark, false if light or out of bounds. */
bool miniqr_getModule(const uint8_t buf[MINIQR_BUF_LEN], int x, int y);

#ifdef __cplusplus
}
#endif
