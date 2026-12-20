/* poki_vstr.c - Small dynamic string.
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * A minimal growable string. It is not a drop-in sds; it is a small,
 * self-contained buffer that covers the needs of config parsing and IPC.
 * Growth uses checked arithmetic and pokiMalloc/pokiRealloc.
 */

#include "poki_vstr.h"

#include "poki_mem.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* =============================================================================
 * Helpers
 * ==========================================================================*/

/* Return a pointer to an empty NUL byte for uninitialized strings. */
static const char *vstrEmpty(void) {
    return "";
}

/* Ensure s has room for need bytes plus NUL terminator. */
static int vstrGrow(pokiVstr *s, size_t need) {
    size_t cap = 0;
    size_t want = 0;
    char *next = NULL;

    if (s == NULL) return POKI_EINVAL;
    if (need < s->len) return POKI_EINVAL; /* would shrink unexpectedly */
    if (pokiAddSize(need, 1, &want) != POKI_OK) return POKI_EINVAL;

    cap = (s->cap == 0) ? 32 : s->cap;
    while (cap < want) {
        size_t grown = 0;
        if (pokiMulSize(cap, 2, &grown) != POKI_OK) {
            cap = want;
            break;
        }
        cap = grown;
    }
    if (cap < want) cap = want;

    next = (char *)pokiRealloc(s->data, cap);
    if (next == NULL) return POKI_ENOMEM;
    s->data = next;
    s->cap = cap;
    return POKI_OK;
}

/* =============================================================================
 * Public API
 * ==========================================================================*/

void pokiVstrInit(pokiVstr *s) {
    if (s == NULL) return;
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

void pokiVstrFree(pokiVstr *s) {
    if (s == NULL) return;
    pokiFree(s->data);
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

size_t pokiVstrLen(const pokiVstr *s) {
    if (s == NULL) return 0;
    return s->len;
}

const char *pokiVstrCStr(const pokiVstr *s) {
    if (s == NULL || s->data == NULL) return vstrEmpty();
    return s->data;
}

int pokiVstrReserve(pokiVstr *s, size_t need) {
    if (s == NULL) return POKI_EINVAL;
    if (need <= s->len) return POKI_OK;
    return vstrGrow(s, need);
}

int pokiVstrAppendLen(pokiVstr *s, const void *data, size_t len) {
    size_t need = 0;
    int rc = POKI_OK;

    if (s == NULL) return POKI_EINVAL;
    if (len == 0) return POKI_OK;
    if (data == NULL) return POKI_EINVAL;
    if (pokiAddSize(s->len, len, &need) != POKI_OK) return POKI_EINVAL;
    rc = vstrGrow(s, need);
    if (rc != POKI_OK) return rc;
    memcpy(s->data + s->len, data, len);
    s->len = need;
    s->data[s->len] = '\0';
    return POKI_OK;
}

int pokiVstrAppend(pokiVstr *s, const char *cstr) {
    if (cstr == NULL) return POKI_EINVAL;
    return pokiVstrAppendLen(s, cstr, strlen(cstr));
}

int pokiVstrAppendChar(pokiVstr *s, char c) {
    return pokiVstrAppendLen(s, &c, 1);
}

int pokiVstrSetLen(pokiVstr *s, const void *data, size_t len) {
    if (s == NULL) return POKI_EINVAL;
    s->len = 0;
    if (s->data != NULL) s->data[0] = '\0';
    if (len == 0) return POKI_OK;
    return pokiVstrAppendLen(s, data, len);
}

int pokiVstrSet(pokiVstr *s, const char *cstr) {
    if (cstr == NULL) return POKI_EINVAL;
    return pokiVstrSetLen(s, cstr, strlen(cstr));
}

void pokiVstrClear(pokiVstr *s) {
    if (s == NULL) return;
    s->len = 0;
    if (s->data != NULL) s->data[0] = '\0';
}

int pokiVstrAppendFmt(pokiVstr *s, const char *fmt, ...) {
    va_list ap;
    va_list ap2;
    int n = 0;
    size_t need = 0;
    int rc = POKI_OK;

    if (s == NULL || fmt == NULL) return POKI_EINVAL;

    va_start(ap, fmt);
    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return POKI_EIO;
    }

    if (pokiAddSize(s->len, (size_t)n, &need) != POKI_OK) {
        va_end(ap2);
        return POKI_EINVAL;
    }
    rc = vstrGrow(s, need);
    if (rc != POKI_OK) {
        va_end(ap2);
        return rc;
    }
    (void)vsnprintf(s->data + s->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    s->len = need;
    return POKI_OK;
}
