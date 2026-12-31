#pragma once
#include <stdio.h>

typedef struct {
    uint8_t listed[128];
    uint8_t red[128];
    char fmtp[128][128];
    unsigned opus;
} sdp_audio_t;

static void parse_audio_formats(sdp_audio_t *audio, const char *fields)
{
    char token[32];
    unsigned pt;
    if (!READ_FIELD(fields, token) || !read_uint(&fields, &pt) || !READ_FIELD(fields, token)) return;
    while (read_uint(&fields, &pt)) {
        if (pt < 128) audio->listed[pt] = 1;
    }
}

static void parse_audio_attr(sdp_audio_t *audio, const char *line)
{
    unsigned pt;
    if (str_starts_with(line, "a=rtpmap:")) {
        const char *fields = line + 9;
        char codec[64];
        if (!read_uint(&fields, &pt) || pt >= 128 || !audio->listed[pt] || !READ_FIELD(fields, codec)) return;
        if (str_eq_ci(codec, "opus/48000/2") && !audio->opus) audio->opus = pt;
        if (str_eq_ci(codec, "red/48000/2")) audio->red[pt] = 1;
    } else if (str_starts_with(line, "a=fmtp:")) {
        const char *fields = line + 7;
        if (read_uint(&fields, &pt) && pt < 128) {
            fields = next_field(fields);
            copy_str(audio->fmtp[pt], sizeof(audio->fmtp[pt]), fields, strlen(fields));
        }
    }
}

static void select_audio(const sdp_audio_t *audio, tailrtc_sdp_offer_t *out)
{
    if (!audio->opus) return;
    out->audio_pt = (uint8_t)audio->opus;
    char pair[24];
    snprintf(pair, sizeof(pair), "%u/%u", audio->opus, audio->opus);
    for (unsigned pt = 1; pt < 128; pt++) {
        if (audio->red[pt] && pt != audio->opus && strcmp(audio->fmtp[pt], pair) == 0) {
            out->audio_red_pt = (uint8_t)pt;
            break;
        }
    }
    memcpy(out->audio_fmtp, audio->fmtp[audio->opus], sizeof(out->audio_fmtp));
    const char *fp = out->audio_fmtp;
    while (*fp) {
        while (*fp == ' ' || *fp == '\t' || *fp == ';') fp++;
        const char *semi = strchr(fp, ';');
        size_t tlen = semi ? (size_t)(semi - fp) : strlen(fp);
        while (tlen > 0 && (fp[tlen - 1] == ' ' || fp[tlen - 1] == '\t')) {
            tlen--;
        }
        if ((tlen == 8u && strncasecmp(fp, "stereo=1", 8) == 0) ||
            (tlen == 14u && strncasecmp(fp, "sprop-stereo=1", 14) == 0)) {
            out->audio_stereo = 1;
        }
        if (!semi) break;
        fp = semi + 1;
    }
    tailrtc_sdp_dir_t dir = out->msections[out->audio_mline_idx].direction;
    out->has_audio = dir == TAILRTC_DIR_RECVONLY || dir == TAILRTC_DIR_SENDRECV;
}
