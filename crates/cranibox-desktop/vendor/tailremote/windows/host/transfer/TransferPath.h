#pragma once

#include "../../../shared/transfer_path.h"

#include <cctype>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tv::transfer_path {

inline constexpr size_t kMaxRelativePathDepth = 32;
inline constexpr size_t kMaxRelativePathBytes = 1024;
inline constexpr size_t kMaxSegmentBytes = 240;
inline constexpr size_t kMaxTransferIdLen = 48;

inline std::optional<std::string> percentDecodeStrict(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 >= in.size()) return std::nullopt;
            int hi = hex(in[i + 1]);
            int lo = hex(in[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

inline std::string percentDecodeLenient(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex(in[i + 1]);
            int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

inline bool isValidTransferId(std::string_view id) {
    return tr_path_is_valid_transfer_id(id.data(), id.size(), kMaxTransferIdLen);
}

inline bool isWindowsReservedDeviceName(std::string_view seg) {
    return tr_path_is_windows_reserved(seg.data(), seg.size());
}

inline bool isValidWindowsSegment(std::string_view seg) {
    return tr_path_is_valid_windows_segment(seg.data(), seg.size());
}

inline std::optional<std::vector<std::string>> parseSafeRelativePath(
    std::string_view raw, bool percentDecode = true) {
    std::string decodedStorage;
    std::string_view path = raw;
    if (percentDecode) {
        auto dec = percentDecodeStrict(raw);
        if (!dec) return std::nullopt;
        decodedStorage = std::move(*dec);
        path = decodedStorage;
    }
    if (path.empty() || path.size() > kMaxRelativePathBytes) return std::nullopt;
    if (path.front() == '/' || path.front() == '\\' ||
        path.back() == '/' || path.back() == '\\') {
        return std::nullopt;
    }
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7F || c == ':') return std::nullopt;
    }

    std::vector<std::string> segments;
    size_t pos = 0;
    while (pos < path.size()) {
        size_t sep = path.find_first_of("/\\", pos);
        std::string_view seg = (sep == std::string_view::npos)
            ? path.substr(pos)
            : path.substr(pos, sep - pos);
        if (seg.empty() || seg.size() > kMaxRelativePathBytes) return std::nullopt;
        char cleaned[kMaxRelativePathBytes + 1];
        size_t cleanLen = tr_path_strip_bidi_slice(seg.data(), seg.size(), cleaned, sizeof(cleaned));
        std::string_view cleanSeg(cleaned, cleanLen);
        if (!isValidWindowsSegment(cleanSeg)) return std::nullopt;
        if (segments.size() >= kMaxRelativePathDepth) return std::nullopt;
        segments.emplace_back(cleanSeg);
        if (sep == std::string_view::npos) break;
        pos = sep + 1;
        if (pos == path.size()) return std::nullopt;
    }
    if (segments.empty()) return std::nullopt;
    return segments;
}

inline std::string joinPosixRelativePath(const std::vector<std::string>& segments) {
    std::string out;
    for (size_t i = 0; i < segments.size(); ++i) {
        if (i > 0) out.push_back('/');
        out.append(segments[i]);
    }
    return out;
}

enum class DirReserveResult {
    Created,
    Exists,
    Error,
};

// Bounded LRU+TTL cache mapping (destination, transferId, requestedTopDir) -> resolvedTopDir
// so concurrent uploads within one drop share the same reserved top-level directory, while
// independent drops with the same folder name reserve unique sibling folders ("Folder (1)").
class TopDirReservationTable {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr size_t kMaxEntries = 4096;
    static constexpr auto kTtl = std::chrono::hours(1);

    template <class TryCreateFn>
    std::optional<std::string> resolveOrReserve(
        const std::string& destination,
        const std::string& transferId,
        const std::string& requestedTopDir,
        TryCreateFn&& tryCreate,
        Clock::time_point now = Clock::now()) {
        pruneExpired(now);
        const std::string key = destination + '\x1f' + transferId + '\x1f' + requestedTopDir;
        for (auto& entry : entries_) {
            if (entry.key == key) {
                entry.lastUsed = now;
                entry.seq = ++seq_;
                return entry.resolved;
            }
        }
        const DirReserveResult first = tryCreate(requestedTopDir);
        if (first == DirReserveResult::Created) {
            store(key, requestedTopDir, now);
            return requestedTopDir;
        }
        if (first == DirReserveResult::Error) return std::nullopt;

        for (int i = 1; i <= 999; ++i) {
            std::string candidate = requestedTopDir + " (" + std::to_string(i) + ")";
            const DirReserveResult res = tryCreate(candidate);
            if (res == DirReserveResult::Created) {
                store(key, candidate, now);
                return candidate;
            }
            if (res == DirReserveResult::Error) return std::nullopt;
        }
        return std::nullopt;
    }

    size_t size() const { return entries_.size(); }

private:
    struct Entry {
        std::string key;
        std::string resolved;
        Clock::time_point lastUsed;
        uint64_t seq;
    };

    void pruneExpired(Clock::time_point now) {
        std::erase_if(entries_, [&](const Entry& e) { return (now - e.lastUsed) > kTtl; });
    }

    void store(const std::string& key, const std::string& resolved, Clock::time_point now) {
        const uint64_t nextSeq = ++seq_;
        if (entries_.size() >= kMaxEntries) {
            size_t oldest = 0;
            for (size_t i = 1; i < entries_.size(); ++i) {
                if (entries_[i].seq < entries_[oldest].seq) oldest = i;
            }
            entries_[oldest] = Entry{key, resolved, now, nextSeq};
            return;
        }
        entries_.push_back(Entry{key, resolved, now, nextSeq});
    }

    std::vector<Entry> entries_;
    uint64_t seq_ = 0;
};

} // namespace tv::transfer_path
