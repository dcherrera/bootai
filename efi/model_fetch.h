/*
 * model_fetch.h — model weights over the network: a manifest of files with
 * sizes and SHA-256, each file fetched with ba_http_fetch and checked.
 *
 * Model store layout (any static HTTP server):
 *   <store>/<name>/manifest    "<size> <sha256 hex> <file>\n" per file
 *   <store>/<name>/model.btw
 *   <store>/<name>/vocab.btv
 */

#ifndef BOOTAI_MODEL_FETCH_H
#define BOOTAI_MODEL_FETCH_H

#include <stdint.h>

#define BA_MANIFEST_MAX   8
#define BA_MANIFEST_NAME  64

typedef struct {
    uint64_t size;
    uint8_t  sha256[32];
    char     name[BA_MANIFEST_NAME];
} ba_manifest_entry;

/*
 * Parse a manifest. Blank lines and '#' comments are skipped. A file name is
 * [A-Za-z0-9._-] only, no leading '.', so it can't leave the model's folder.
 * Returns the number of entries, or -(line number) of the first bad line.
 */
int ba_manifest_parse(const char *buf, int len, ba_manifest_entry *out, int max);

/* Index of the entry called name, or -1 */
int ba_manifest_find(const ba_manifest_entry *e, int n, const char *name);

/*
 * Fetch, check and load a model: spec is a URL ("http://a.b.c.d:port/dir/")
 * or a name looked up in model_store= from the config. Replaces the loaded
 * model only when everything checked out. Returns 1 on success.
 */
int ba_netload(const char *spec);

/* The id /v1/models reports: "bootai-<name>" of the last model loaded */
extern char g_model_id[64];
void ba_set_model_id(const char *name);

/* Fetch one URL, print its size and SHA-256, free it (link check) */
int ba_netget(const char *url);

#endif /* BOOTAI_MODEL_FETCH_H */
