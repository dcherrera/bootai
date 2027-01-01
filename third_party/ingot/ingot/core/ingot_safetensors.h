/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
#ifndef INGOT_SAFETENSORS_H
#define INGOT_SAFETENSORS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Safe tensor serialization format.
 * Replaces HuggingFace safetensors.
 *
 * Format:
 *   - 8 bytes: header length (little-endian u64)
 *   - N bytes: JSON header with tensor metadata
 *   - Remaining: raw tensor data
 */

/* ============================================================= */
/* Types                                                         */
/* ============================================================= */

/* Safetensors data types (matches safetensors spec) */
typedef enum {
    INGOT_FS_DTYPE_F32,
    INGOT_FS_DTYPE_F64,
    INGOT_FS_DTYPE_F16,
    INGOT_FS_DTYPE_BF16,
    INGOT_FS_DTYPE_I8,
    INGOT_FS_DTYPE_I16,
    INGOT_FS_DTYPE_I32,
    INGOT_FS_DTYPE_I64,
    INGOT_FS_DTYPE_U8,
    INGOT_FS_DTYPE_U16,
    INGOT_FS_DTYPE_U32,
    INGOT_FS_DTYPE_U64,
    INGOT_FS_DTYPE_BOOL,
    INGOT_FS_DTYPE_UNKNOWN
} ingot_fs_dtype;

/* Tensor info */
typedef struct {
    char* name;
    ingot_fs_dtype dtype;
    int64_t* shape;
    int ndim;
    size_t data_offset;
    size_t data_size;
} ingot_fs_tensor_info;

/* Safetensors file handle */
typedef struct ingot_fs_file ingot_fs_file;

/* Writer for creating new safetensors files */
typedef struct ingot_fs_writer ingot_fs_writer;

/* ============================================================= */
/* Reading                                                       */
/* ============================================================= */

/* Open safetensors file (memory-maps the file) */
ingot_fs_file* ingot_fs_open(const char* path);

/* Open from memory buffer (does not copy) */
ingot_fs_file* ingot_fs_open_buffer(const void* data, size_t size);

/* Close file and free resources */
void ingot_fs_close(ingot_fs_file* f);

/* Get number of tensors in file */
int ingot_fs_num_tensors(ingot_fs_file* f);

/* Get list of tensor names (returns array of strings, caller must free array but not strings) */
const char** ingot_fs_tensor_names(ingot_fs_file* f, int* count);

/* Check if tensor exists */
bool ingot_fs_has_tensor(ingot_fs_file* f, const char* name);

/* Get tensor info (returns NULL if not found) */
ingot_fs_tensor_info* ingot_fs_get_info(ingot_fs_file* f, const char* name);

/* Free tensor info */
void ingot_fs_free_info(ingot_fs_tensor_info* info);

/* Get raw tensor data pointer (zero-copy, points into mmap'd region) */
const void* ingot_fs_get_data(ingot_fs_file* f, const char* name);

/* Get tensor data with type checking (returns NULL if dtype mismatch) */
const float* ingot_fs_get_f32(ingot_fs_file* f, const char* name);
const double* ingot_fs_get_f64(ingot_fs_file* f, const char* name);
const int32_t* ingot_fs_get_i32(ingot_fs_file* f, const char* name);
const int64_t* ingot_fs_get_i64(ingot_fs_file* f, const char* name);
const uint8_t* ingot_fs_get_u8(ingot_fs_file* f, const char* name);

/* ============================================================= */
/* Metadata                                                      */
/* ============================================================= */

/* Get metadata value (returns NULL if not found) */
const char* ingot_fs_get_metadata(ingot_fs_file* f, const char* key);

/* Get all metadata keys */
const char** ingot_fs_metadata_keys(ingot_fs_file* f, int* count);

/* ============================================================= */
/* Writing                                                       */
/* ============================================================= */

/* Create new safetensors writer */
ingot_fs_writer* ingot_fs_writer_new(void);

/* Free writer */
void ingot_fs_writer_free(ingot_fs_writer* w);

/* Add metadata */
void ingot_fs_writer_add_metadata(ingot_fs_writer* w, const char* key, const char* value);

/* Add tensor to writer */
void ingot_fs_writer_add_tensor(ingot_fs_writer* w, const char* name, ingot_fs_dtype dtype,
                          const int64_t* shape, int ndim, const void* data);

/* Add float32 tensor (convenience) */
void ingot_fs_writer_add_f32(ingot_fs_writer* w, const char* name,
                       const int64_t* shape, int ndim, const float* data);

/* Write to file */
bool ingot_fs_writer_save(ingot_fs_writer* w, const char* path);

/* Write to memory buffer (caller must free) */
void* ingot_fs_writer_to_buffer(ingot_fs_writer* w, size_t* size);

/* ============================================================= */
/* Utility                                                       */
/* ============================================================= */

/* Get dtype name string */
const char* ingot_fs_dtype_name(ingot_fs_dtype dtype);

/* Get dtype size in bytes */
size_t ingot_fs_dtype_size(ingot_fs_dtype dtype);

/* Parse dtype from string */
ingot_fs_dtype ingot_fs_dtype_from_string(const char* s);

/* Print file summary */
void ingot_fs_print(ingot_fs_file* f);

#ifdef __cplusplus
}
#endif

#endif /* INGOT_SAFETENSORS_H */
