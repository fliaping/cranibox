#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tv::hevc {

using Bytes = std::span<const uint8_t>;

struct Bits {
    Bytes data;
    size_t pos = 0;
    bool valid = true;

    void skip(size_t count) {
        if (count > data.size() * 8 - pos) valid = false;
        else pos += count;
    }

    unsigned read(unsigned count = 1) {
        size_t start = pos;
        skip(count);
        if (!valid) return 0;
        unsigned value = 0;
        for (size_t i = start; i < pos; ++i)
            value = (value << 1) | ((data[i / 8] >> (7 - i % 8)) & 1);
        return value;
    }

    unsigned ue() {
        unsigned zeros = 0;
        while (valid && !read()) {
            if (++zeros > 31) {
                valid = false;
                return 0;
            }
        }
        return (1u << zeros) - 1 + read(zeros);
    }

    void codes(unsigned count) {
        for (; count && valid; --count) ue();
    }
};

inline void profileTierLevel(Bits& b, unsigned layers) {
    b.skip(96);
    unsigned flags[7]{};
    for (unsigned i = 0; i < layers; ++i) flags[i] = b.read(2);
    if (layers) b.skip(2 * (8 - layers));
    for (unsigned i = 0; i < layers; ++i) {
        if (flags[i] & 2) b.skip(88);
        if (flags[i] & 1) b.skip(8);
    }
}

inline bool scalingList(Bits& b) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned matrix = 0; matrix < 6; matrix += size == 3 ? 3 : 1) {
            if (!b.read()) {
                if (b.ue() > matrix) return false;
            } else {
                if (size > 1) b.ue(); // signed DC coefficient
                b.codes(size == 0 ? 16 : 64);
            }
        }
    }
    return b.valid;
}

inline bool shortTermRefs(Bits& b) {
    const unsigned sets = b.ue();
    if (sets > 64) return false;
    unsigned previous = 0;
    for (unsigned i = 0; i < sets; ++i) {
        unsigned count = 0;
        if (i && b.read()) {
            b.skip(1);
            b.ue();
            for (unsigned j = 0; j <= previous; ++j)
                if (b.read() || b.read()) ++count;
        } else {
            const unsigned negative = b.ue(), positive = b.ue();
            if (negative > 16 || positive > 16) return false;
            count = negative + positive;
            for (unsigned j = 0; j < count; ++j) {
                b.ue();
                b.skip(1);
            }
        }
        if (!b.valid || count > 16) return false;
        previous = count;
    }
    return b.valid;
}

inline bool hrdParameters(Bits& b, unsigned layers) {
    const unsigned types = b.read(2);
    const bool subPic = types && b.read();
    if (subPic) b.skip(19);
    if (types) b.skip(subPic ? 27 : 23);
    for (unsigned i = 0; i <= layers; ++i) {
        const bool fixed = b.read() || b.read();
        if (fixed) b.ue();
        const bool lowDelay = !fixed && b.read();
        const unsigned cpbMinus1 = lowDelay ? 0 : b.ue();
        if (cpbMinus1 > 31) return false;
        for (int j = 0; j < std::popcount(types); ++j) {
            for (unsigned k = 0; k <= cpbMinus1; ++k) {
                b.codes(subPic ? 4 : 2);
                b.skip(1);
            }
        }
    }
    return b.valid;
}

inline bool vuiTail(Bits& b, unsigned layers) {
    if (b.read()) b.codes(2); // chroma location
    b.skip(3);
    if (b.read()) b.codes(4); // default display window
    if (b.read()) {
        b.skip(64);
        if (b.read()) b.ue();
        if (b.read() && !hrdParameters(b, layers)) return false;
    }
    if (b.read()) {
        b.skip(3);
        b.codes(5);
    }
    if (b.read()) return false; // SPS extensions
    if (!b.read()) return false; // rbsp_stop_one_bit
    const size_t padding = b.data.size() * 8 - b.pos;
    return padding < 8 && b.read(static_cast<unsigned>(padding)) == 0;
}

inline bool colourPosition(Bytes rbsp, size_t& position) {
    Bits b{rbsp};
    b.skip(4);
    const unsigned layers = b.read(3);
    if (layers > 6 || (!b.read() && !layers)) return false;
    profileTierLevel(b, layers);
    if (b.ue() > 15) return false;
    const unsigned chroma = b.ue();
    if (chroma > 3) return false;
    if (chroma == 3) b.skip(1);
    if (!b.ue() || !b.ue()) return false;
    if (b.read()) b.codes(4); // conformance window
    if (b.ue() > 8 || b.ue() > 8) return false;
    const unsigned pocMinus4 = b.ue();
    if (pocMinus4 > 12) return false;
    b.codes(b.read() ? 3 * (layers + 1) : 3);
    b.codes(6); // coding and transform block sizes
    if (b.read() && b.read() && !scalingList(b)) return false;
    b.skip(2);
    if (b.read()) {
        b.skip(8);
        b.codes(2);
        b.skip(1);
    }
    if (!shortTermRefs(b)) return false;
    if (b.read()) {
        const unsigned count = b.ue();
        if (count > 32) return false;
        b.skip(count * (pocMinus4 + 5));
    }
    b.skip(2);
    if (!b.read()) return b.valid; // no VUI
    if (b.read() && b.read(8) == 255) b.skip(32);
    if (b.read()) b.skip(1);
    if (!b.read()) return b.valid; // no video signal type
    if (b.read(3) > 5) return false; // video_format
    b.skip(1); // video_full_range_flag
    if (b.read()) return true; // existing colour description
    position = b.pos;
    return vuiTail(b, layers);
}

inline bool unescape(Bytes payload, std::vector<uint8_t>& rbsp) {
    unsigned zeros = 0;
    for (size_t i = 0; i < payload.size(); ++i) {
        const uint8_t byte = payload[i];
        if (zeros == 2 && byte <= 3) {
            if (byte != 3 || i + 1 == payload.size() || payload[i + 1] > 3) return false;
            zeros = 0;
            continue;
        }
        rbsp.push_back(byte);
        zeros = byte ? 0 : zeros + 1;
    }
    return true;
}

inline void appendEscaped(Bytes rbsp, std::vector<uint8_t>& output) {
    unsigned zeros = 0;
    for (uint8_t byte : rbsp) {
        if (zeros == 2 && byte <= 3) {
            output.push_back(3);
            zeros = 0;
        }
        output.push_back(byte);
        zeros = byte ? 0 : zeros + 1;
    }
}

inline size_t startCode(Bytes packet, size_t offset) {
    for (size_t i = offset + 2; i < packet.size(); ++i)
        if (packet[i] == 1 && !packet[i - 1] && !packet[i - 2]) return i - 2;
    return packet.size();
}

// Returns an empty buffer when the original Annex B packet can be used.
inline std::vector<uint8_t> patchColour(Bytes packet, bool hdr) {
    std::vector<uint8_t> output;
    size_t copied = 0;
    size_t start = startCode(packet, 0);
    while (start < packet.size()) {
        const size_t header = start + 3;
        start = startCode(packet, header);
        if (header == start || ((packet[header] >> 1) & 63) != 33) continue;
        if (start - header < 3 || packet[header] != 0x42 || packet[header + 1] != 1) return {};
        const size_t payload = header + 2;
        size_t end = start;
        while (end > payload && packet[end - 1] == 0) --end;
        std::vector<uint8_t> rbsp;
        rbsp.reserve(end - payload + 3);
        size_t position = 0;
        if (!unescape(packet.subspan(payload, end - payload), rbsp) ||
            !colourPosition(rbsp, position)) return {};
        if (!position) continue;

        // Replace the flag and insert three octets at the same bit offset.
        const size_t flag = position - 1;
        rbsp[flag / 8] |= uint8_t(0x80 >> (flag % 8));
        const size_t index = position / 8;
        const unsigned shift = position % 8;
        const unsigned colour = hdr ? 0x091009 : 0x010101;
        const unsigned suffix = 0xffu >> shift;
        const unsigned original = rbsp[index];
        const unsigned word = ((original & ~suffix) << 24) |
                              (colour << (8 - shift)) | (original & suffix);
        rbsp.insert(rbsp.begin() + index, 3, 0);
        for (unsigned i = 0; i < 4; ++i) rbsp[index + i] = uint8_t(word >> (24 - i * 8));

        output.reserve(packet.size() + 4);
        output.insert(output.end(), packet.begin() + copied, packet.begin() + payload);
        appendEscaped(rbsp, output);
        copied = end;
    }
    if (copied) output.insert(output.end(), packet.begin() + copied, packet.end());
    return output;
}

} // namespace tv::hevc
