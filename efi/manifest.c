/*
 * manifest.c — model manifest parsing for ba_netload. Pure functions (no
 * UEFI calls), so the host tests build them as is.
 */

#include "model_fetch.h"

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int name_char(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

int ba_manifest_parse(const char *buf, int len, ba_manifest_entry *out, int max) {
    int count = 0, lineno = 0, p = 0;
    while (p < len) {
        int eol = p;
        while (eol < len && buf[eol] != '\n') eol++;
        int end = eol;
        if (end > p && buf[end - 1] == '\r') end--;
        lineno++;
        int q = p;
        p = eol + 1;
        while (q < end && (buf[q] == ' ' || buf[q] == '\t')) q++;
        if (q == end || buf[q] == '#') continue;
        if (count >= max) return -lineno;

        ba_manifest_entry *e = &out[count];
        uint64_t size = 0;
        int digits = 0;
        while (q < end && buf[q] >= '0' && buf[q] <= '9') {
            if (++digits > 15) return -lineno;
            size = size * 10 + (uint64_t)(buf[q++] - '0');
        }
        if (!digits || q >= end || buf[q] != ' ') return -lineno;
        while (q < end && buf[q] == ' ') q++;

        for (int i = 0; i < 32; i++) {
            if (q + 1 >= end) return -lineno;
            int hi = hexval(buf[q]), lo = hexval(buf[q + 1]);
            if (hi < 0 || lo < 0) return -lineno;
            e->sha256[i] = (uint8_t)(hi << 4 | lo);
            q += 2;
        }
        if (q >= end || buf[q] != ' ') return -lineno;
        while (q < end && buf[q] == ' ') q++;

        int n = 0;
        while (q < end && buf[q] != ' ' && buf[q] != '\t') {
            if (!name_char(buf[q]) || n >= BA_MANIFEST_NAME - 1) return -lineno;
            e->name[n++] = buf[q++];
        }
        e->name[n] = 0;
        while (q < end && (buf[q] == ' ' || buf[q] == '\t')) q++;
        if (n == 0 || e->name[0] == '.' || q != end) return -lineno;
        if (ba_manifest_find(out, count, e->name) >= 0) return -lineno;   /* listed twice */
        e->size = size;
        count++;
    }
    return count;
}

int ba_manifest_find(const ba_manifest_entry *e, int n, const char *name) {
    for (int i = 0; i < n; i++) {
        int j = 0;
        while (e[i].name[j] && e[i].name[j] == name[j]) j++;
        if (e[i].name[j] == 0 && name[j] == 0) return i;
    }
    return -1;
}
