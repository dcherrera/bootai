/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file   ingot_reader.c
 * @brief  .ingot random-access reader: validation, decode, version 1 rebuild (see header).
 *
 * @status Active
 * @issues None
 * @todo   None
 */
#include "ingot_reader.h"

#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ingot/codec/ingot_tensor_codec.h"
#include "ingot/codec/ingot_match.h"
#include "ingot/container/ingot_base.h"
#include "ingot/container/ingot_dirtail.h"
#include "ingot/core/ingot_error.h"
#include "ingot/core/ingot_hash.h"
#include "ingot/core/ingot_parallel.h"

struct ingot_reader {
    uint8_t *map;
    uint64_t size;
    ingot_file_header header;
    ingot_entry *entries;
    ingot_dir_tail tail;   /* version 4 */
    ingot_base_set *refs;  /* external refs of match entries, or NULL */
};

static int parse_file(ingot_reader *r) {
    int rc = ingot_header_parse(r->map, (size_t)r->size, &r->header);
    if (rc == -INGOT_ETRUNCATED)
        rc = -INGOT_EFORMAT;
    if (!rc && r->header.file_size != r->size)
        rc = -INGOT_EFORMAT;
    uint64_t used = r->header.dir_size;
    const uint8_t *dir = r->map + r->header.dir_offset;
    if (!rc && (r->header.dir_offset > r->size || r->header.dir_size > r->size - r->header.dir_offset))
        rc = -INGOT_EFORMAT;
    if (!rc)
        rc = r->header.version >= 4 ? ingot_directory_parse_used(dir, r->header.dir_size,
                                                                 r->header.entry_count,
                                                                 &r->entries, &used)
                                    : ingot_directory_parse(dir, r->header.dir_size,
                                                            r->header.entry_count, &r->entries);
    for (size_t i = 0; !rc && i < r->header.entry_count; i++)
        rc = ingot_entry_check(&r->entries[i], &r->header);
    if (!rc && r->header.version >= 4)
        rc = ingot_dir_tail_parse(dir + used, (size_t)(r->header.dir_size - used), r->entries,
                                  r->header.entry_count, &r->tail);
    return rc;
}

int ingot_reader_open(const char *path, ingot_reader **out) {
    if (!path || !out)
        return -INGOT_EINVAL;
    ingot_reader *r = calloc(1, sizeof(*r));
    if (!r)
        return -INGOT_ENOMEM;
    int fd = open(path, O_RDONLY);
    struct stat st;
    int rc = (fd >= 0 && fstat(fd, &st) == 0) ? 0 : -INGOT_EIO;
    if (!rc) {
        r->size = (uint64_t)st.st_size;
        rc = r->size >= 8 ? 0 : -INGOT_EFORMAT;
    }
    if (!rc) {
        void *m = mmap(NULL, (size_t)r->size, PROT_READ, MAP_PRIVATE, fd, 0);
        r->map = m == MAP_FAILED ? NULL : m;
        rc = r->map ? 0 : -INGOT_EIO;
    }
    if (fd >= 0)
        close(fd);
    if (!rc)
        rc = parse_file(r);
    if (rc) {
        ingot_reader_close(r);
        return rc;
    }
    *out = r;
    return 0;
}

int ingot_reader_probe(const char *path, uint32_t *version) {
    if (!path)
        return -INGOT_EINVAL;
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -INGOT_EIO;
    uint8_t h[8];
    ssize_t n = read(fd, h, sizeof(h));
    close(fd);
    if (n < 0)
        return -INGOT_EIO;
    if (n < (ssize_t)sizeof(h) || memcmp(h, INGOT_MAGIC, INGOT_MAGIC_BYTES))
        return 0;
    if (version)
        *version = (uint32_t)h[4] | ((uint32_t)h[5] << 8) | ((uint32_t)h[6] << 16) |
                   ((uint32_t)h[7] << 24);
    return 1;
}

void ingot_reader_close(ingot_reader *r) {
    if (!r)
        return;
    ingot_entries_free(r->entries, r->header.entry_count);
    ingot_dir_tail_release(&r->tail);
    if (r->map)
        munmap(r->map, (size_t)r->size);
    free(r);
}

const ingot_file_header *ingot_reader_header(const ingot_reader *r) {
    return r ? &r->header : NULL;
}

size_t ingot_reader_count(const ingot_reader *r) { return r ? r->header.entry_count : 0; }

const ingot_entry *ingot_reader_entry(const ingot_reader *r, size_t i) {
    return (r && i < r->header.entry_count) ? &r->entries[i] : NULL;
}

size_t ingot_reader_ref_count(const ingot_reader *r) { return r ? r->tail.ref_count : 0; }

const ingot_entry *ingot_reader_ref(const ingot_reader *r, size_t k) {
    return (r && k < r->tail.ref_count) ? &r->tail.refs[k] : NULL;
}

const uint8_t *ingot_reader_payload(const ingot_reader *r, size_t i, uint64_t *size) {
    const ingot_entry *e = ingot_reader_entry(r, i);
    if (!e)
        return NULL;
    if (size)
        *size = e->payload_size;
    return r->map + e->payload_offset;
}

int ingot_reader_find(const ingot_reader *r, const char *name, size_t *index) {
    for (size_t i = 0; r && name && i < r->header.entry_count; i++) {
        if (r->entries[i].name[0] && !strcmp(r->entries[i].name, name)) {
            *index = i;
            return 0;
        }
    }
    return -INGOT_ENOTFOUND;
}

uint64_t ingot_reader_file_size(const ingot_reader *r) { return r ? r->size : 0; }

uint64_t ingot_reader_source_size(const ingot_reader *r) {
    return r ? r->header.source_size : 0;
}

const uint8_t *ingot_reader_source_header(const ingot_reader *r, uint64_t *size) {
    *size = r->header.source_header_size;
    return r->map + r->header.source_header_offset;
}

static int is_delta(ingot_mode m) {
    return ingot_mode_uses_base(m);
}

/* The whole base tensor of a delta entry, checked against the stored base hash. */
static int load_base(const ingot_entry *e, ingot_base_set *base, const uint8_t **data) {
    ingot_base_tensor t;
    if (!base || ingot_base_set_find(base, e->name, &t) || t.size != e->source_size ||
        (e->mode != INGOT_MODE_BLOCK_DELTA && t.dtype != e->dtype))
        return -INGOT_EBASE;
    int rc = ingot_base_set_load(base, &t, data);
    if (rc)
        return rc == -INGOT_EUNSUPPORTED ? -INGOT_EBASE : rc;
    return ingot_hash64(*data, (size_t)e->source_size) == e->base_hash ? 0 : -INGOT_EBASE;
}

/* Entries (and external refs) decoded during one top-level decode, so a chain of dependents
 * decodes each source once. */
typedef struct {
    uint8_t **entry; /* [entry_count] */
    uint8_t **ref;   /* [ref_count] */
} decode_cache;

static int decode_into(const ingot_reader *r, size_t i, ingot_base_set *base, int threads,
                       decode_cache *cache, uint8_t *out);

/* Earlier entry j, decoded once into the cache. */
static int cached_entry(const ingot_reader *r, size_t j, ingot_base_set *base, int threads,
                        decode_cache *cache, const uint8_t **data) {
    const ingot_entry *e = &r->entries[j];
    if (!cache->entry[j]) {
        uint8_t *buf = malloc((size_t)(e->source_size ? e->source_size : 1));
        int rc = buf ? decode_into(r, j, base, threads, cache, buf) : -INGOT_ENOMEM;
        if (rc) {
            free(buf);
            return rc;
        }
        cache->entry[j] = buf;
    }
    *data = cache->entry[j];
    return 0;
}

/* External ref k from the reader's ref set, checked against its recorded hash. */
static int cached_ref(const ingot_reader *r, uint32_t k, decode_cache *cache,
                      const uint8_t **data) {
    const ingot_entry *e = &r->tail.refs[k];
    ingot_base_tensor t;
    if (!cache->ref[k]) {
        if (!r->refs || ingot_base_set_find(r->refs, e->name, &t) || t.size != e->source_size ||
            t.dtype != e->dtype)
            return -INGOT_EBASE;
        uint8_t *buf = malloc((size_t)(e->source_size ? e->source_size : 1));
        int rc = buf ? ingot_base_set_read(r->refs, &t, 0, buf, (size_t)e->source_size)
                     : -INGOT_ENOMEM;
        if (!rc && ingot_hash64(buf, (size_t)e->source_size) != e->hash)
            rc = -INGOT_EBASE;
        if (rc) {
            free(buf);
            return rc == -INGOT_EUNSUPPORTED ? -INGOT_EBASE : rc;
        }
        cache->ref[k] = buf;
    }
    *data = cache->ref[k];
    return 0;
}

/* A predict or match entry: its sources first (each strictly earlier or external, so this
 * terminates), then the entry against them. */
static int decode_dependent(const ingot_reader *r, const ingot_entry *e, size_t i,
                            ingot_base_set *base, int threads, decode_cache *cache,
                            uint8_t *out) {
    uint32_t index[INGOT_MATCH_MAX_SOURCES] = {0}, n = 0, count = r->header.entry_count;
    const uint32_t *list = NULL;
    if (e->mode == INGOT_MODE_PREDICT) {
        n = ingot_partner_list(e->base_hash, index);
    } else {
        n = ingot_dir_tail_sources(&r->tail, i, &list);
        memcpy(index, list, n * sizeof(*index));
    }
    ingot_partner_data partners[INGOT_MATCH_MAX_SOURCES] = {{0}};
    int rc = n && n <= INGOT_MATCH_MAX_SOURCES ? 0 : -INGOT_EFORMAT;
    for (uint32_t j = 0; !rc && j < n; j++) {
        const uint8_t *data = NULL;
        if (index[j] == INGOT_MATCH_SELF_REF && e->mode == INGOT_MODE_MATCH) {
            partners[j] = (ingot_partner_data){e, NULL};
            continue;
        }
        if (index[j] >= count && e->mode == INGOT_MODE_MATCH) {
            rc = index[j] - count < r->tail.ref_count
                     ? cached_ref(r, index[j] - count, cache, &data)
                     : -INGOT_EFORMAT;
            partners[j] = (ingot_partner_data){&r->tail.refs[index[j] - count], data};
            continue;
        }
        rc = index[j] < i ? cached_entry(r, index[j], base, threads, cache, &data)
                          : -INGOT_EFORMAT;
        partners[j] = (ingot_partner_data){&r->entries[index[j]], data};
    }
    if (!rc)
        rc = ingot_tensor_decode_payload(e, r->map + e->payload_offset, e->payload_size, 1, NULL,
                                         partners, threads, out);
    return rc;
}

static int decode_into(const ingot_reader *r, size_t i, ingot_base_set *base, int threads,
                       decode_cache *cache, uint8_t *out) {
    const ingot_entry *e = &r->entries[i];
    const uint8_t *payload = r->map + e->payload_offset;
    const uint8_t *base_bytes = NULL;
    int rc = is_delta(e->mode) ? load_base(e, base, &base_bytes) : 0;
    if (!rc && e->mode == INGOT_MODE_RAW)
        memcpy(out, payload, (size_t)e->source_size);
    else if (!rc && (e->mode == INGOT_MODE_PREDICT || e->mode == INGOT_MODE_MATCH))
        rc = decode_dependent(r, e, i, base, threads, cache, out);
    else if (!rc)
        rc = ingot_tensor_decode_payload(e, payload, e->payload_size, r->header.version >= 2,
                                         base_bytes, NULL, threads, out);
    if (!rc && ingot_hash64(out, (size_t)e->source_size) != e->hash)
        rc = -INGOT_ECORRUPT;
    return rc;
}

void ingot_reader_set_refs(ingot_reader *r, ingot_base_set *refs) {
    if (r)
        r->refs = refs;
}

int ingot_reader_decode(const ingot_reader *r, size_t i, ingot_base_set *base, int threads,
                        uint8_t *out) {
    if (!r || !out || i >= r->header.entry_count)
        return -INGOT_EINVAL;
    size_t count = r->header.entry_count, refs = r->tail.ref_count;
    decode_cache cache = {calloc(count ? count : 1, sizeof(uint8_t *)),
                          calloc(refs ? refs : 1, sizeof(uint8_t *))};
    int rc = cache.entry && cache.ref ? decode_into(r, i, base, threads, &cache, out)
                                      : -INGOT_ENOMEM;
    for (size_t j = 0; cache.entry && j < count; j++)
        free(cache.entry[j]);
    for (size_t k = 0; cache.ref && k < refs; k++)
        free(cache.ref[k]);
    free(cache.entry);
    free(cache.ref);
    return rc;
}

/* Entries a decode_many chunk takes per thread. */
enum { MANY_JOBS_PER_THREAD = 4 };

/* Entry i's sources: predict partners or match sources, *n of them (0 for other modes). */
static int entry_sources(const ingot_reader *r, size_t i, uint32_t *index, uint32_t *n) {
    const ingot_entry *e = &r->entries[i];
    const uint32_t *list = NULL;
    *n = 0;
    if (e->mode == INGOT_MODE_PREDICT) {
        *n = ingot_partner_list(e->base_hash, index);
    } else if (e->mode == INGOT_MODE_MATCH) {
        *n = ingot_dir_tail_sources(&r->tail, i, &list);
        if (*n > INGOT_MATCH_MAX_SOURCES)
            return -INGOT_EFORMAT;
        memcpy(index, list, *n * sizeof(*index));
    }
    return (e->mode == INGOT_MODE_PREDICT || e->mode == INGOT_MODE_MATCH) &&
                   (!*n || *n > INGOT_MATCH_MAX_SOURCES)
               ? -INGOT_EFORMAT
               : 0;
}

typedef struct {
    const ingot_reader *r;
    size_t n;
    const size_t *index;
    uint8_t *const *out;
    size_t *pos;   /* [entry_count]: set position, or SIZE_MAX */
    uint8_t *done; /* [n] */
} many_set;

/* Every source of set member k that is itself in the set is done. */
static int member_ready(const many_set *m, size_t k) {
    uint32_t index[INGOT_MATCH_MAX_SOURCES], n = 0;
    if (entry_sources(m->r, m->index[k], index, &n))
        return 1; /* fails when prepared */
    for (uint32_t j = 0; j < n; j++)
        if (index[j] < m->r->header.entry_count && m->pos[index[j]] != SIZE_MAX &&
            !m->done[m->pos[index[j]]])
            return 0;
    return 1;
}

/* Set member k as a payload job: its base or sources bound (raw entries are copied now). */
static int prepare_member(const many_set *m, size_t k, ingot_base_set *base, int threads,
                          decode_cache *cache, ingot_payload_job *job,
                          ingot_partner_data *parts) {
    const ingot_reader *r = m->r;
    size_t i = m->index[k];
    const ingot_entry *e = &r->entries[i];
    uint32_t index[INGOT_MATCH_MAX_SOURCES], n = 0, count = r->header.entry_count;
    *job = (ingot_payload_job){e, r->map + e->payload_offset, e->payload_size,
                               r->header.version >= 2, NULL, NULL, m->out[k], 0};
    if (e->mode == INGOT_MODE_RAW) {
        memcpy(m->out[k], job->payload, (size_t)e->source_size);
        job->entry = NULL;
        return 0;
    }
    if (is_delta(e->mode))
        return load_base(e, base, &job->base);
    int rc = entry_sources(r, i, index, &n);
    for (uint32_t j = 0; !rc && j < n; j++) {
        const uint8_t *data = NULL;
        if (index[j] == INGOT_MATCH_SELF_REF && e->mode == INGOT_MODE_MATCH) {
            parts[j] = (ingot_partner_data){e, NULL};
        } else if (index[j] >= count && e->mode == INGOT_MODE_MATCH) {
            rc = index[j] - count < r->tail.ref_count
                     ? cached_ref(r, index[j] - count, cache, &data)
                     : -INGOT_EFORMAT;
            parts[j] = (ingot_partner_data){&r->tail.refs[index[j] - count], data};
        } else if (index[j] >= i) {
            rc = -INGOT_EFORMAT;
        } else {
            size_t at = m->pos[index[j]];
            rc = at != SIZE_MAX ? 0 : cached_entry(r, index[j], base, threads, cache, &data);
            parts[j] = (ingot_partner_data){&r->entries[index[j]], at != SIZE_MAX ? m->out[at] : data};
        }
    }
    job->framed = n ? 1 : job->framed; /* predict and match payloads are always framed */
    job->partners = n ? parts : NULL;
    return rc;
}

/* Ask the kernel to start reading members[0..c)'s payloads (the next chunk), so the disk
 * reads them while the current chunk decodes. */
static void prefetch_members(const many_set *m, const size_t *members, size_t c) {
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t mask = (uintptr_t)(page > 0 ? page : 4096) - 1;
    for (size_t k = 0; k < c; k++) {
        const ingot_entry *e = &m->r->entries[m->index[members[k]]];
        uintptr_t lo = (uintptr_t)(m->r->map + e->payload_offset) & ~mask;
        uintptr_t hi = (uintptr_t)(m->r->map + e->payload_offset + e->payload_size);
        if (hi > lo)
            posix_madvise((void *)lo, (size_t)(hi - lo), POSIX_MADV_WILLNEED);
    }
}

typedef struct {
    ingot_payload_job *jobs;
    const many_set *m;
    const size_t *members;
} many_hash_job;

static int many_hash(void *ctx, size_t c) {
    many_hash_job *h = ctx;
    size_t k = h->members[c];
    const ingot_entry *e = &h->m->r->entries[h->m->index[k]];
    ingot_payload_job *j = &h->jobs[c];
    if (!j->rc && ingot_hash64(h->m->out[k], (size_t)e->source_size) != e->hash)
        j->rc = -INGOT_ECORRUPT;
    return 0;
}

/* Members[0..c) of one chunk: prepared, decoded side by side, hashes checked. */
static int decode_chunk(const many_set *m, const size_t *members, size_t c, ingot_base_set *base,
                        int threads, decode_cache *cache, ingot_payload_job *jobs,
                        ingot_partner_data (*parts)[INGOT_MATCH_MAX_SOURCES], size_t *failed) {
    ingot_payload_job *coded = jobs + c; /* packed: the members with a payload to decode */
    size_t nc = 0, from[64];
    int rc = 0; /* chunk <= 32 */
    for (size_t k = 0; k < c; k++) {
        jobs[k].rc = prepare_member(m, members[k], base, threads, cache, &jobs[k], parts[k]);
        if (!jobs[k].rc && jobs[k].entry) {
            coded[nc] = jobs[k];
            from[nc++] = k;
        }
    }
    if (nc)
        rc = ingot_tensor_decode_payloads(coded, nc, threads);
    for (size_t q = 0; q < nc; q++)
        jobs[from[q]].rc = coded[q].rc;
    for (size_t k = 0; k < c; k++)
        jobs[k].entry = &m->r->entries[m->index[members[k]]];
    many_hash_job hj = {jobs, m, members};
    rc = ingot_parallel_for(c, threads, many_hash, &hj);
    for (size_t k = 0; !rc && k < c; k++)
        if ((rc = jobs[k].rc) && failed)
            *failed = members[k];
    return rc;
}

int ingot_reader_decode_many(const ingot_reader *r, size_t n, const size_t *index,
                             uint8_t *const *out, ingot_base_set *base, int threads,
                             size_t *failed) {
    if (!r || (n && (!index || !out)))
        return -INGOT_EINVAL;
    size_t count = r->header.entry_count, refs = r->tail.ref_count;
    size_t chunk = (size_t)(threads > 1 ? threads : 1) * MANY_JOBS_PER_THREAD;
    chunk = chunk < 32 ? chunk : 32;
    many_set m = {r, n, index, out, malloc((count ? count : 1) * sizeof(size_t)),
                  calloc(n ? n : 1, 1)};
    decode_cache cache = {calloc(count ? count : 1, sizeof(uint8_t *)),
                          calloc(refs ? refs : 1, sizeof(uint8_t *))};
    size_t *wave = malloc((n ? n : 1) * sizeof(size_t));
    ingot_payload_job *jobs = calloc(2 * chunk, sizeof(*jobs));
    ingot_partner_data(*parts)[INGOT_MATCH_MAX_SOURCES] = calloc(chunk, sizeof(*parts));
    int rc = m.pos && m.done && cache.entry && cache.ref && wave && jobs && parts ? 0
                                                                                : -INGOT_ENOMEM;
    for (size_t i = 0; !rc && i < count; i++)
        m.pos[i] = SIZE_MAX;
    for (size_t k = 0; !rc && k < n; k++) {
        if (index[k] >= count || !out[k] || m.pos[index[k]] != SIZE_MAX)
            rc = -INGOT_EINVAL;
        else
            m.pos[index[k]] = k;
    }
    for (size_t left = n; !rc && left;) {
        size_t w = 0;
        for (size_t k = 0; k < n; k++)
            if (!m.done[k] && member_ready(&m, k))
                wave[w++] = k;
        rc = w ? 0 : -INGOT_EFORMAT; /* sources come before their dependents */
        prefetch_members(&m, wave, w < chunk ? w : chunk);
        for (size_t at = 0; !rc && at < w; at += chunk) {
            size_t c = w - at < chunk ? w - at : chunk;
            if (at + c < w)
                prefetch_members(&m, wave + at + c, w - at - c < chunk ? w - at - c : chunk);
            rc = decode_chunk(&m, wave + at, c, base, threads, &cache, jobs, parts, failed);
            for (size_t k = 0; k < c; k++)
                m.done[wave[at + k]] = 1;
        }
        left -= rc ? 0 : w;
    }
    for (size_t j = 0; cache.entry && j < count; j++)
        free(cache.entry[j]);
    for (size_t k = 0; cache.ref && k < refs; k++)
        free(cache.ref[k]);
    free(cache.entry);
    free(cache.ref);
    free(parts);
    free(jobs);
    free(wave);
    free(m.done);
    free(m.pos);
    return rc;
}

/* macOS write(2) rejects counts above INT_MAX; larger tensors go in 1 GiB pieces. */
enum { MAX_WRITE = 1 << 30 };

static int write_all_at(int fd, const uint8_t *p, uint64_t n, uint64_t at) {
    while (n) {
        ssize_t w = pwrite(fd, p, (size_t)(n < MAX_WRITE ? n : MAX_WRITE), (off_t)at);
        if (w <= 0)
            return -INGOT_EIO;
        p += w;
        n -= (uint64_t)w;
        at += (uint64_t)w;
    }
    return 0;
}

int ingot_reader_rebuild(const ingot_reader *r, const char *dst_path, ingot_base_set *base,
                         int threads) {
    if (!r || !dst_path)
        return -INGOT_EINVAL;
    int fd = open(dst_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -INGOT_EIO;
    int rc = write_all_at(fd, r->map + r->header.source_header_offset,
                          r->header.source_header_size, 0);
    uint8_t *buf = NULL;
    uint64_t cap = 0;
    for (size_t i = 0; !rc && i < r->header.entry_count; i++) {
        const ingot_entry *e = &r->entries[i];
        if (e->source_size > cap) {
            free(buf);
            cap = e->source_size;
            buf = malloc((size_t)cap);
            rc = buf ? 0 : -INGOT_ENOMEM;
        }
        if (!rc)
            rc = ingot_reader_decode(r, i, base, threads, buf);
        if (!rc)
            rc = write_all_at(fd, buf, e->source_size, e->source_offset);
    }
    if (!rc && ftruncate(fd, (off_t)r->header.source_size))
        rc = -INGOT_EIO;
    free(buf);
    if (close(fd) && !rc)
        rc = -INGOT_EIO;
    if (rc)
        unlink(dst_path);
    return rc;
}
