#ifndef TAILRTC_RTP_HEADER_H
#define TAILRTC_RTP_HEADER_H

/* Validate RTP header per RFC 3550 and compute total header length within limit. */
static int srtp_parse_rtp_header(const uint8_t *buf,
                                 size_t limit,
                                 size_t *out_hdr_len,
                                 uint16_t *out_seq,
                                 uint32_t *out_ssrc)
{
    if (limit < 12u) {
        return -1;
    }
    if ((buf[0] >> 6) != 2u) {
        return -1;
    }

    size_t cc = (size_t)(buf[0] & 0x0Fu);
    int has_ext = (buf[0] & 0x10u) != 0u;
    size_t hdr_len = 12u + cc * 4u;
    if (hdr_len > limit) {
        return -1;
    }
    if (has_ext) {
        if (hdr_len + 4u > limit) {
            return -1;
        }
        size_t ext_words = (size_t)read_be16(buf + hdr_len + 2u);
        size_t ext_bytes = ext_words * 4u;
        if (ext_bytes > limit - (hdr_len + 4u)) {
            return -1;
        }
        hdr_len += 4u + ext_bytes;
    }

    *out_hdr_len = hdr_len;
    *out_seq = read_be16(buf + 2u);
    *out_ssrc = read_be32(buf + 8u);
    return 0;
}

#endif
