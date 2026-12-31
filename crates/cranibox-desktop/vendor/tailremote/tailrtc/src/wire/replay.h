#ifndef TAILRTC_REPLAY_H
#define TAILRTC_REPLAY_H

#include <stdint.h>

#define SRTP_REPLAY_WINDOW 64u

static uint64_t srtp_index(uint32_t roc, uint16_t seq)
{
    return (uint64_t)roc * 65536ULL + seq;
}

/* RFC 3711 Appendix A ROC estimation */
static int srtp_estimate_roc(uint32_t roc, uint16_t s_l, uint16_t seq, uint32_t *out_v)
{
    if (s_l < 32768u) {
        if ((int32_t)seq - (int32_t)s_l > 32768) {
            if (roc == 0u) {
                return -1;
            }
            *out_v = roc - 1u;
        } else {
            *out_v = roc;
        }
    } else {
        if ((int32_t)s_l - 32768 > (int32_t)seq) {
            if (roc == 0xFFFFFFFFu) {
                return -1;
            }
            *out_v = roc + 1u;
        } else {
            *out_v = roc;
        }
    }
    return 0;
}

static int replay_allowed(uint64_t mask, int64_t delta)
{
    if (delta > 0) return 1;
    if (delta <= -(int64_t)SRTP_REPLAY_WINDOW) return 0;
    return ((mask >> (unsigned)-delta) & 1ULL) == 0;
}

static uint64_t replay_update(uint64_t mask, int64_t delta)
{
    if (delta >= (int64_t)SRTP_REPLAY_WINDOW) return 1ULL;
    if (delta > 0) return (mask << (unsigned)delta) | 1ULL;
    return mask | (1ULL << (unsigned)-delta);
}

#endif
