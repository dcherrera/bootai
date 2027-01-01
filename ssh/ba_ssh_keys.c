/*
 * ba_ssh_keys.c — authorized_keys parsing (ssh-ed25519 only).
 */

#include "ssh/ba_ssh_keys.h"
#include "ssh/ba_ssh_wire.h"

static int is_key_type(const char *p, size_t n) {
    /* OpenSSH key type names all start "ssh-", "ecdsa-" or "sk-" */
    return (n >= 4 && p[0] == 's' && p[1] == 's' && p[2] == 'h' && p[3] == '-') ||
           (n >= 6 && p[0] == 'e' && p[1] == 'c' && p[2] == 'd' && p[3] == 's' && p[4] == 'a' && p[5] == '-') ||
           (n >= 3 && p[0] == 's' && p[1] == 'k' && p[2] == '-');
}

int ba_ssh_parse_authorized_keys(const char *text, size_t n, uint8_t keys[][32], int max) {
    int count = 0;
    size_t i = 0;
    while (i < n) {
        size_t end = i;
        while (end < n && text[end] != '\n') end++;
        size_t a = i;
        while (a < end && (text[a] == ' ' || text[a] == '\t' || text[a] == '\r')) a++;
        i = end + 1;
        if (a == end || text[a] == '#') continue;

        size_t b = a;
        while (b < end && text[b] != ' ' && text[b] != '\t') b++;
        if (!is_key_type(text + a, b - a)) return -1;          /* an options field */
        if (!ba_str_is((const uint8_t *)text + a, b - a, "ssh-ed25519")) continue;

        size_t c = b;
        while (c < end && (text[c] == ' ' || text[c] == '\t')) c++;
        size_t d = c;
        while (d < end && text[d] != ' ' && text[d] != '\t' && text[d] != '\r') d++;
        uint8_t blob[64];
        int bl = ba_b64_decode(text + c, d - c, blob, sizeof(blob));
        if (bl != 51) return -1;
        ba_rd r;
        uint32_t tn, kn;
        ba_rd_init(&r, blob, (size_t)bl);
        const uint8_t *t = ba_rd_str(&r, &tn);
        const uint8_t *k = ba_rd_str(&r, &kn);
        if (!ba_rd_done(&r) || kn != 32 || !ba_str_is(t, tn, "ssh-ed25519")) return -1;
        if (count < max) {
            for (int j = 0; j < 32; j++) keys[count][j] = k[j];
            count++;
        }
    }
    return count;
}

int ba_ssh_source_ok(const uint8_t peer[4], const uint8_t ip[4], const uint8_t mask[4]) {
    int rfc1918 = peer[0] == 10 || (peer[0] == 172 && (peer[1] & 0xf0) == 16) ||
                  (peer[0] == 192 && peer[1] == 168);
    if (!rfc1918) return 0;
    for (int i = 0; i < 4; i++)
        if ((peer[i] & mask[i]) != (ip[i] & mask[i])) return 0;
    return 1;
}
