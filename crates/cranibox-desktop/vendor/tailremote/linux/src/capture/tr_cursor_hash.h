#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TR_CURSOR_SHAPE_COUNT 15u
#define TR_CURSOR_HASH_CAP 32768u
#define TR_CURSOR_SIGNATURE_CAP (TR_CURSOR_SHAPE_COUNT * 128u)

typedef struct {
    uint8_t grid[256];
    uint8_t aspect, shape;
} tr_cursor_signature_t;

typedef struct { uint64_t hash; uint8_t shape; bool used; } tr_cursor_hash_entry_t;
typedef struct {
    tr_cursor_hash_entry_t entries[TR_CURSOR_HASH_CAP];
    size_t count, signature_count;
    tr_cursor_signature_t signatures[TR_CURSOR_SIGNATURE_CAP];
} tr_cursor_hash_t;

typedef struct {
    char theme[256];
    char paths[4096];
    unsigned size;
} tr_cursor_theme_t;

const char *tr_cursor_shape_name(uint8_t shape);
uint64_t tr_cursor_bitmap_hash(const uint8_t *pixels, size_t length,
                               uint32_t width, uint32_t height, uint32_t stride,
                               bool bgra);
uint8_t tr_cursor_hash_lookup(const tr_cursor_hash_t *table, uint64_t hash);
bool tr_cursor_hash_file(tr_cursor_hash_t *table, const char *path, uint8_t shape);
void tr_cursor_theme_settings(tr_cursor_theme_t *settings);
void tr_cursor_hash_load(tr_cursor_hash_t *table, const tr_cursor_theme_t *settings);

uint8_t tr_cursor_bitmap_match(const tr_cursor_hash_t *table, const uint8_t *pixels,
                               size_t length, uint32_t width, uint32_t height,
                               uint32_t stride, bool bgra, bool opaque,
                               uint64_t *out_hash);
