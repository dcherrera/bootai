/*
 * test_netfetch.c — host test: the pure parts of weights over HTTP.
 *
 *   sha256:   FIPS 180-4 vectors ("", "abc", 448-bit, 1M x 'a'), streamed in
 *             odd-sized pieces; one flipped byte changes the digest
 *   url:      http://a.b.c.d[:port][/path]; names, bad octets, ports refused
 *   head:     status + Content-Length; MORE until the blank line; chunked,
 *             missing, bad and conflicting Content-Length refused
 *   manifest: size + sha256 + name lines; comments; bad hex, path names,
 *             duplicates, too many entries refused
 */

#include "efi/ba_sha256.h"
#include "efi/http_fetch.h"
#include "efi/model_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, msg) do { if (c) printf("ok   %s\n", msg); \
                           else { printf("FAIL %s\n", msg); fails++; } } while (0)

static void hex(const uint8_t *d, char *out) {
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static int sha_is(const void *data, uint64_t n, const char *want) {
    uint8_t d[32];
    char h[65];
    ba_sha256(data, n, d);
    hex(d, h);
    return strcmp(h, want) == 0;
}

static void test_sha256(void) {
    CHECK(sha_is("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256 empty");
    CHECK(sha_is("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc");
    const char *m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    CHECK(sha_is(m448, strlen(m448), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
          "sha256 448-bit (two blocks of padding)");

    uint64_t n = 1000000;
    char *a = malloc(n);
    memset(a, 'a', n);
    CHECK(sha_is(a, n, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256 1M x a");

    /* the same 1M streamed in pieces that straddle block edges */
    ba_sha256_ctx c;
    ba_sha256_init(&c);
    uint64_t off = 0, step = 1;
    while (off < n) {
        uint64_t k = step > n - off ? n - off : step;
        ba_sha256_update(&c, a + off, k);
        off += k;
        step = step * 3 % 997 + 1;
    }
    uint8_t d[32];
    char h[65];
    ba_sha256_final(&c, d);
    hex(d, h);
    CHECK(strcmp(h, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0") == 0,
          "sha256 1M x a streamed in odd pieces");

    a[123456] ^= 1;
    CHECK(!sha_is(a, n, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"),
          "sha256 one flipped bit changes the digest");
    free(a);
}

static void test_url(void) {
    uint8_t ip[4];
    uint16_t port;
    char path[64];
    CHECK(ba_http_parse_url("http://192.0.2.7:8123/models/x/manifest", ip, &port, path, 64) == 0 &&
          ip[0] == 192 && ip[3] == 7 && port == 8123 && strcmp(path, "/models/x/manifest") == 0,
          "url ip:port/path");
    CHECK(ba_http_parse_url("HTTP://192.168.0.1", ip, &port, path, 64) == 0 && port == 80 &&
          strcmp(path, "/") == 0, "url no port, no path -> :80 /");
    CHECK(ba_http_parse_url("http://host.local/x", ip, &port, path, 64) != 0, "url host name refused (no DNS)");
    CHECK(ba_http_parse_url("http://1.2.3.256/", ip, &port, path, 64) != 0, "url octet > 255 refused");
    CHECK(ba_http_parse_url("http://1.2.3/", ip, &port, path, 64) != 0, "url three octets refused");
    CHECK(ba_http_parse_url("http://1.2.3.4:0/", ip, &port, path, 64) != 0, "url port 0 refused");
    CHECK(ba_http_parse_url("http://1.2.3.4:65536/", ip, &port, path, 64) != 0, "url port 65536 refused");
    CHECK(ba_http_parse_url("https://1.2.3.4/", ip, &port, path, 64) != 0, "url https refused");
    CHECK(ba_http_parse_url("http://1.2.3.4/a b", ip, &port, path, 64) != 0, "url space in path refused");
    CHECK(ba_http_parse_url("http://1.2.3.4/aaaaaaaaaaaaaaaa", ip, &port, path, 8) != 0, "url path too long refused");
}

static int head(const char *s, int *status, uint64_t *cl, int *hl) {
    return ba_http_parse_head(s, (int)strlen(s), status, cl, hl);
}

static void test_head(void) {
    int st, hl;
    uint64_t cl;
    const char *ok = "HTTP/1.0 200 OK\r\nContent-Type: x\r\nContent-Length: 12345678901\r\n\r\nBODY";
    CHECK(head(ok, &st, &cl, &hl) == BA_HTTP_HEAD_OK && st == 200 && cl == 12345678901ull &&
          hl == (int)strlen(ok) - 4, "head 200 + 64-bit Content-Length, body offset");
    CHECK(head("HTTP/1.1 200 OK\ncontent-length:5\n\nhello", &st, &cl, &hl) == BA_HTTP_HEAD_OK &&
          cl == 5 && hl == 34, "head bare \\n lines, lower-case header");
    CHECK(head("HTTP/1.0 200 OK\r\nContent-Length: 5\r\n", &st, &cl, &hl) == BA_HTTP_HEAD_MORE,
          "head truncated before the blank line -> MORE");
    CHECK(head("HTTP/1.0 20", &st, &cl, &hl) == BA_HTTP_HEAD_MORE, "head truncated status -> MORE");
    CHECK(head("HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_CHUNKED,
          "head chunked refused");
    CHECK(head("HTTP/1.0 200 OK\r\nServer: x\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_NOLENGTH,
          "head 200 with no Content-Length refused");
    CHECK(head("HTTP/1.0 200 OK\r\nContent-Length: 12x\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_NOLENGTH,
          "head bad Content-Length refused");
    CHECK(head("HTTP/1.0 200 OK\r\nContent-Length: 9999999999999999\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_NOLENGTH,
          "head oversized Content-Length refused");
    CHECK(head("HTTP/1.0 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_NOLENGTH,
          "head two different Content-Lengths refused");
    CHECK(head("HTTP/1.0 404 Not Found\r\n\r\n", &st, &cl, &hl) == BA_HTTP_HEAD_OK && st == 404 && cl == UINT64_MAX,
          "head 404 without a length parses (caller refuses the status)");
    CHECK(head("ICY 200 OK\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_STATUS, "head not HTTP refused");
    CHECK(head("HTTP/1.0 2x0 OK\r\n\r\n", &st, &cl, &hl) == BA_HTTP_ERR_STATUS, "head bad status code refused");
}

#define H1 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define H2 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

static int man(const char *s, ba_manifest_entry *e, int max) {
    return ba_manifest_parse(s, (int)strlen(s), e, max);
}

static void test_manifest(void) {
    ba_manifest_entry e[BA_MANIFEST_MAX];
    const char *ok = "# smollm\n150000000 " H1 " model.btw\r\n\n1216516  " H2 "  vocab.btv\n";
    CHECK(man(ok, e, BA_MANIFEST_MAX) == 2 && e[0].size == 150000000 && e[0].sha256[0] == 0xba &&
          e[0].sha256[31] == 0xad && strcmp(e[1].name, "vocab.btv") == 0 && e[1].size == 1216516,
          "manifest two entries, comment, blank line, CRLF, extra spaces");
    CHECK(ba_manifest_find(e, 2, "vocab.btv") == 1 && ba_manifest_find(e, 2, "vocab") == -1 &&
          ba_manifest_find(e, 2, "model.btw.x") == -1, "manifest find is exact");
    CHECK(man("5 " H1 " model.btw", e, BA_MANIFEST_MAX) == 1, "manifest last line without newline");
    CHECK(man("5 " H1 "\n", e, BA_MANIFEST_MAX) == -1, "manifest missing name refused");
    CHECK(man("# x\n5 ba78 model.btw\n", e, BA_MANIFEST_MAX) == -2, "manifest short hash refused (line 2)");
    CHECK(man("5 " "ga7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" " m\n", e, BA_MANIFEST_MAX) == -1,
          "manifest non-hex refused");
    CHECK(man("5 " H1 " ../etc/passwd\n", e, BA_MANIFEST_MAX) == -1, "manifest path in name refused");
    CHECK(man("5 " H1 " sub/model.btw\n", e, BA_MANIFEST_MAX) == -1, "manifest slash in name refused");
    CHECK(man("5 " H1 " .hidden\n", e, BA_MANIFEST_MAX) == -1, "manifest leading dot refused");
    CHECK(man("5 " H1 " a b\n", e, BA_MANIFEST_MAX) == -1, "manifest trailing junk refused");
    CHECK(man("x " H1 " a\n", e, BA_MANIFEST_MAX) == -1, "manifest bad size refused");
    CHECK(man("5 " H1 " a\n6 " H2 " a\n", e, BA_MANIFEST_MAX) == -2, "manifest duplicate name refused");
    CHECK(man("1 " H1 " a\n2 " H1 " b\n3 " H1 " c\n", e, 2) == -3, "manifest more entries than room refused");
}

int main(void) {
    test_sha256();
    test_url();
    test_head();
    test_manifest();
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
