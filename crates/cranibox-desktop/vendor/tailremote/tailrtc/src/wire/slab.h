#ifndef TAILRTC_SLAB_H
#define TAILRTC_SLAB_H

#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

/* ---- Slab ring buffer (zero malloc on hot RTP send path) ---- */
#define TAILRTC_SLAB_SLOTS 2048u
#define TAILRTC_SLAB_MASK  (TAILRTC_SLAB_SLOTS - 1u)
#define TAILRTC_SLAB_SLOT_SIZE 1500u

typedef struct tailrtc_slab_slot_s {
    _Alignas(4) uint8_t data[TAILRTC_SLAB_SLOT_SIZE];
    uint16_t len;
    uint8_t hdr_len;
    uint8_t twcc_offset; /* 0 if no TWCC ext, else byte offset of 2-byte BE twcc_seq */
    uint64_t enqueue_ms;
} tailrtc_slab_slot_t;

_Static_assert(_Alignof(tailrtc_slab_slot_t) >= 4 &&
               (sizeof(tailrtc_slab_slot_t) % 4) == 0 &&
               (offsetof(tailrtc_slab_slot_t, data) % 4) == 0,
               "tailrtc_slab_slot_t must be 4-byte aligned for SRTP");

typedef struct tailrtc_slab_s {
    tailrtc_slab_slot_t slots[TAILRTC_SLAB_SLOTS];
    _Atomic uint32_t head; /* producer write index */
    _Atomic uint32_t tail; /* consumer read index */
    _Atomic uint64_t drops;
} tailrtc_slab_t;

void tailrtc_slab_init(tailrtc_slab_t *slab);
uint8_t *tailrtc_slab_acquire_write(tailrtc_slab_t *slab, uint32_t *out_idx);
void tailrtc_slab_commit_write(tailrtc_slab_t *slab, uint32_t idx, uint16_t len, uint64_t enqueue_ms);
void tailrtc_slab_commit_write_ex(tailrtc_slab_t *slab,
                                  uint32_t idx,
                                  uint16_t len,
                                  uint8_t hdr_len,
                                  uint8_t twcc_offset,
                                  uint64_t enqueue_ms);
const uint8_t *tailrtc_slab_peek_read(tailrtc_slab_t *slab, uint32_t *out_idx, uint16_t *out_len, uint64_t *out_enqueue_ms);
tailrtc_slab_slot_t *tailrtc_slab_peek_slot(tailrtc_slab_t *slab, uint32_t *out_idx);
void tailrtc_slab_release_read(tailrtc_slab_t *slab, uint32_t idx);
uint32_t tailrtc_slab_used(const tailrtc_slab_t *slab);

#endif
