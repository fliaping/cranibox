#include "Transfer.h"
#include "TransferInternal.h"
#include "media/DesktopSync.h"
#include "I18n.h"
#include "WinFs.h"
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

namespace tv {
using namespace transfer_detail;

namespace {
using Microsoft::WRL::ComPtr;

struct ScopedHGlobal {
    HGLOBAL h = nullptr;
    ScopedHGlobal() = default;
    explicit ScopedHGlobal(HGLOBAL handle) : h(handle) {}
    ~ScopedHGlobal() { if (h) GlobalFree(h); }
    ScopedHGlobal(const ScopedHGlobal&) = delete;
    ScopedHGlobal& operator=(const ScopedHGlobal&) = delete;
    ScopedHGlobal(ScopedHGlobal&& o) noexcept : h(o.h) { o.h = nullptr; }
    ScopedHGlobal& operator=(ScopedHGlobal&& o) noexcept {
        if (this != &o) { if (h) GlobalFree(h); h = o.h; o.h = nullptr; }
        return *this;
    }
    explicit operator bool() const { return h != nullptr; }
    HGLOBAL release() { HGLOBAL out = h; h = nullptr; return out; }
};

struct ClipboardOwner {
    HWND hwnd = nullptr;
    ClipboardOwner() {
        hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    }
    ~ClipboardOwner() {
        if (hwnd) DestroyWindow(hwnd);
    }
    ClipboardOwner(const ClipboardOwner&) = delete;
    ClipboardOwner& operator=(const ClipboardOwner&) = delete;
};

struct ScopedClipboardLock {
    std::unique_lock<std::mutex> opLock;
    bool open = false;
    ScopedClipboardLock() = default;
    ScopedClipboardLock(std::unique_lock<std::mutex> lock, bool isOpen)
        : opLock(std::move(lock)), open(isOpen) {}
    ~ScopedClipboardLock() {
        if (open) CloseClipboard();
    }
    ScopedClipboardLock(const ScopedClipboardLock&) = delete;
    ScopedClipboardLock& operator=(const ScopedClipboardLock&) = delete;
    ScopedClipboardLock(ScopedClipboardLock&& o) noexcept
        : opLock(std::move(o.opLock)), open(o.open) {
        o.open = false;
    }
    explicit operator bool() const { return open; }
    void reset() {
        if (open) {
            CloseClipboard();
            open = false;
        }
        if (opLock.owns_lock()) opLock.unlock();
    }
};

ScopedClipboardLock acquireClipboard(std::mutex& clipboardMutex, HWND owner = nullptr, int maxAttempts = 6) {
    for (int i = 0; i < maxAttempts; ++i) {
        std::unique_lock<std::mutex> lock(clipboardMutex);
        if (OpenClipboard(owner)) {
            return ScopedClipboardLock(std::move(lock), true);
        }
        lock.unlock();
        if (i + 1 < maxAttempts) Sleep(10);
    }
    return {};
}

bool isConcealedClipboard() {
    static const UINT kFmtExclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    if (kFmtExclude != 0 && IsClipboardFormatAvailable(kFmtExclude)) {
        return true;
    }
    static const UINT kFmtCanHistory = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    if (kFmtCanHistory != 0 && IsClipboardFormatAvailable(kFmtCanHistory)) {
        if (HANDLE h = GetClipboardData(kFmtCanHistory)) {
            if (GlobalSize(h) >= sizeof(DWORD)) {
                if (const auto* val = static_cast<const DWORD*>(GlobalLock(h))) {
                    const DWORD allowed = *val;
                    GlobalUnlock(h);
                    if (allowed == 0) return true;
                }
            }
        }
    }
    return false;
}

ClipboardTextStatus readBoundedClipboardText(HANDLE h, std::string& out) {
    out.clear();
    if (!h) return ClipboardTextStatus::Empty;
    const size_t maxWchars = static_cast<size_t>(GlobalSize(h)) / sizeof(wchar_t);
    const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h));
    if (!wptr) return ClipboardTextStatus::Empty;
    struct UnlockGuard { HANDLE h; ~UnlockGuard() { GlobalUnlock(h); } } unlock{h};
    return decodeBoundedUtf16ToUtf8(wptr, maxWchars, Transfer::kMaxClipboardTextBytes, out);
}

bool htmlContainsMedia(std::string_view html) {
    std::string lower;
    lower.reserve(html.size());
    for (unsigned char c : html) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower.find("data:image/") != std::string::npos) return true;
    static constexpr std::string_view kTags[] = {
        "<img", "<svg", "<picture", "<canvas", "<video", "<object"
    };
    for (auto tag : kTags) {
        size_t pos = 0;
        while ((pos = lower.find(tag, pos)) != std::string::npos) {
            size_t end = pos + tag.size();
            if (end >= lower.size()) return true;
            unsigned char next = static_cast<unsigned char>(lower[end]);
            if (!std::isalnum(next) && next != '_' && next != '-') return true;
            pos = end;
        }
    }
    return false;
}

std::string formatCfHtml(const std::string& html) {
    constexpr std::string_view kPrefix = "<!--StartFragment-->";
    constexpr std::string_view kSuffix = "<!--EndFragment-->";
    char header[160];
    int headerLen = std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        size_t{0}, size_t{0}, size_t{0}, size_t{0});
    if (headerLen <= 0) return {};
    const size_t startHtml = static_cast<size_t>(headerLen);
    const size_t startFragment = startHtml + kPrefix.size();
    const size_t endFragment = startFragment + html.size();
    const size_t endHtml = endFragment + kSuffix.size();
    std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        startHtml, endHtml, startFragment, endFragment);
    std::string out;
    out.reserve(endHtml);
    out.append(header, startHtml);
    out.append(kPrefix);
    out.append(html);
    out.append(kSuffix);
    return out;
}

struct DecodedClipboardImage {
    ScopedHGlobal dibv5;
    ScopedHGlobal png;
    UINT pngFormat = 0;
};

constexpr size_t kMaxEncodedClipboardImageBytes = 32u * 1024u * 1024u;
constexpr uint64_t kMaxDecodedClipboardImageBytes = 64u * 1024u * 1024u;

bool isImageExtension(const std::wstring& path) {
    auto ext = fs::extension(path);
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp" || ext == L".gif" || ext == L".bmp";
}

std::vector<BYTE> readBoundedFileBytes(const std::wstring& path, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    struct HandleGuard { HANDLE h; ~HandleGuard() { CloseHandle(h); } } guard{h};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
        return {};
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart <= 0 || static_cast<uint64_t>(fileSize.QuadPart) > maxBytes)
        return {};
    const size_t size = static_cast<size_t>(fileSize.QuadPart);
    std::vector<BYTE> buf(size);
    size_t offset = 0;
    while (offset < size) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, buf.data() + offset, chunk, &got, nullptr) || got == 0) return {};
        offset += got;
    }
    return buf;
}

DecodedClipboardImage prepareClipboardImageFromBytes(const std::vector<BYTE>& encoded) {
    DecodedClipboardImage out;
    if (encoded.empty() || encoded.size() > kMaxEncodedClipboardImageBytes) return out;
    static std::mutex imageDecodeMutex;
    std::lock_guard decodeLock(imageDecodeMutex);

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (coHr == S_OK || coHr == S_FALSE);
    struct CoGuard { bool active; ~CoGuard() { if (active) CoUninitialize(); } } coGuard{uninit};
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) return out;

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return out;
    ComPtr<IWICStream> wicStream;
    if (FAILED(factory->CreateStream(&wicStream))) return out;
    if (FAILED(wicStream->InitializeFromMemory(const_cast<WICInProcPointer>(encoded.data()), static_cast<DWORD>(encoded.size()))))
        return out;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
        return out;
    GUID containerFormat{};
    const bool isPngContainer = SUCCEEDED(decoder->GetContainerFormat(&containerFormat)) &&
                                InlineIsEqualGUID(containerFormat, GUID_ContainerFormatPng);

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return out;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return out;
    const uint64_t pixelBytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4u;
    if (pixelBytes > kMaxDecodedClipboardImageBytes) return out;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter))) return out;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return out;

    ComPtr<IWICBitmapFlipRotator> flipper;
    if (FAILED(factory->CreateBitmapFlipRotator(&flipper))) return out;
    if (FAILED(flipper->Initialize(converter.Get(), WICBitmapTransformFlipVertical))) return out;

    const size_t totalBytes = sizeof(BITMAPV5HEADER) + static_cast<size_t>(pixelBytes);
    ScopedHGlobal mem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes));
    if (!mem) return out;
    auto* hdr = static_cast<BITMAPV5HEADER*>(GlobalLock(mem.h));
    if (!hdr) return out;
    hdr->bV5Size = sizeof(BITMAPV5HEADER);
    hdr->bV5Width = static_cast<LONG>(w);
    hdr->bV5Height = static_cast<LONG>(h); // positive = bottom-up DIBV5
    hdr->bV5Planes = 1;
    hdr->bV5BitCount = 32;
    hdr->bV5Compression = BI_BITFIELDS;
    hdr->bV5SizeImage = static_cast<DWORD>(pixelBytes);
    hdr->bV5RedMask   = 0x00FF0000u;
    hdr->bV5GreenMask = 0x0000FF00u;
    hdr->bV5BlueMask  = 0x000000FFu;
    hdr->bV5AlphaMask = 0xFF000000u;
    hdr->bV5CSType    = LCS_sRGB;
    hdr->bV5Intent    = LCS_GM_IMAGES;
    auto* dst = reinterpret_cast<BYTE*>(hdr + 1);
    const HRESULT copyHr = flipper->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixelBytes), dst);
    GlobalUnlock(mem.h);
    if (FAILED(copyHr)) return out;

    out.dibv5 = std::move(mem);
    if (isPngContainer) {
        out.pngFormat = RegisterClipboardFormatW(L"PNG");
        if (out.pngFormat != 0) {
            ScopedHGlobal pngMem(GlobalAlloc(GMEM_MOVEABLE, encoded.size()));
            if (pngMem) {
                if (void* ptr = GlobalLock(pngMem.h)) {
                    std::memcpy(ptr, encoded.data(), encoded.size());
                    GlobalUnlock(pngMem.h);
                    out.png = std::move(pngMem);
                }
            }
        }
    }
    return out;
}

DecodedClipboardImage prepareClipboardImage(const std::wstring& path) {
    auto encoded = readBoundedFileBytes(path, kMaxEncodedClipboardImageBytes);
    if (encoded.empty()) return {};
    return prepareClipboardImageFromBytes(encoded);
}

void appendLE16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void appendLE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void appendLE64(std::vector<uint8_t>& out, uint64_t v) {
    appendLE32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    appendLE32(out, static_cast<uint32_t>(v >> 32));
}

std::vector<uint8_t> makeClipboardRichFrame() {
    return {0x15u};
}

bool encodeWicBitmapToPng(IWICImagingFactory* factory, IWICBitmapSource* source, std::vector<uint8_t>& out) {
    out.clear();
    if (!factory || !source) return false;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (FAILED(encoder->CreateNewFrame(&frame, nullptr))) return false;
    if (FAILED(frame->Initialize(nullptr))) return false;
    UINT w = 0, h = 0;
    if (FAILED(source->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    if (FAILED(frame->SetSize(w, h))) return false;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&format))) return false;
    if (FAILED(frame->WriteSource(source, nullptr))) return false;
    if (FAILED(frame->Commit())) return false;
    if (FAILED(encoder->Commit())) return false;

    HGLOBAL hMem = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &hMem)) || !hMem) return false;
    const SIZE_T sz = GlobalSize(hMem);
    if (sz == 0 || sz > kMaxEncodedClipboardImageBytes) return false;
    const auto* ptr = static_cast<const uint8_t*>(GlobalLock(hMem));
    if (!ptr) return false;
    out.assign(ptr, ptr + sz);
    GlobalUnlock(hMem);
    return !out.empty();
}

// Clipboard MUST already be open by caller. Returns PNG bytes (<= 32 MiB) or empty vector.
std::vector<uint8_t> extractOpenClipboardImagePng() {
    static const UINT kFmtPng = RegisterClipboardFormatW(L"PNG");
    static const UINT kFmtImagePng = RegisterClipboardFormatW(L"image/png");
    for (UINT fmt : {kFmtPng, kFmtImagePng}) {
        if (fmt != 0 && IsClipboardFormatAvailable(fmt)) {
            if (HANDLE h = GetClipboardData(fmt)) {
                const SIZE_T sz = GlobalSize(h);
                if (sz >= 8 && sz <= kMaxEncodedClipboardImageBytes) {
                    if (const auto* ptr = static_cast<const uint8_t*>(GlobalLock(h))) {
                        static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
                        std::vector<uint8_t> png;
                        if (std::memcmp(ptr, kPngSig, sizeof(kPngSig)) == 0) {
                            png.assign(ptr, ptr + sz);
                        }
                        GlobalUnlock(h);
                        if (!png.empty()) return png;
                    }
                }
            }
        }
    }

    // Build an in-memory BMP from CF_DIBV5 or CF_DIB, or read CF_BITMAP, and encode via WIC.
    std::vector<uint8_t> bmp;
    for (UINT fmt : {UINT(CF_DIBV5), UINT(CF_DIB)}) {
        if (!IsClipboardFormatAvailable(fmt)) continue;
        HANDLE h = GetClipboardData(fmt);
        if (!h) continue;
        const SIZE_T dibSize = GlobalSize(h);
        if (dibSize < sizeof(BITMAPINFOHEADER) || dibSize > kMaxDecodedClipboardImageBytes) continue;
        const auto* dib = static_cast<const uint8_t*>(GlobalLock(h));
        if (!dib) continue;
        BITMAPINFOHEADER bih{};
        std::memcpy(&bih, dib, sizeof(bih));
        if (bih.biSize >= sizeof(BITMAPINFOHEADER) && bih.biSize <= dibSize) {
            DWORD colorBytes = 0;
            if (bih.biBitCount <= 8) {
                DWORD colors = bih.biClrUsed ? bih.biClrUsed : (1u << bih.biBitCount);
                colorBytes = colors * sizeof(RGBQUAD);
            } else if (bih.biCompression == BI_BITFIELDS && bih.biSize == sizeof(BITMAPINFOHEADER)) {
                colorBytes = 3u * sizeof(DWORD);
            }
            const DWORD offBits = sizeof(BITMAPFILEHEADER) + bih.biSize + colorBytes;
            if (offBits <= sizeof(BITMAPFILEHEADER) + dibSize) {
                BITMAPFILEHEADER bfh{};
                bfh.bfType = 0x4D42; // 'BM'
                bfh.bfSize = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + dibSize);
                bfh.bfOffBits = offBits;
                bmp.resize(sizeof(BITMAPFILEHEADER) + dibSize);
                std::memcpy(bmp.data(), &bfh, sizeof(bfh));
                std::memcpy(bmp.data() + sizeof(bfh), dib, dibSize);
            }
        }
        GlobalUnlock(h);
        if (!bmp.empty()) break;
    }

    HBITMAP hbmp = (!bmp.empty()) ? nullptr
        : (IsClipboardFormatAvailable(CF_BITMAP) ? static_cast<HBITMAP>(GetClipboardData(CF_BITMAP)) : nullptr);
    if (bmp.empty() && !hbmp) return {};

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (coHr == S_OK || coHr == S_FALSE);
    struct CoGuard { bool active; ~CoGuard() { if (active) CoUninitialize(); } } coGuard{uninit};
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) return {};

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return {};

    std::vector<uint8_t> out;
    if (!bmp.empty()) {
        ComPtr<IWICStream> wicStream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (SUCCEEDED(factory->CreateStream(&wicStream)) &&
            SUCCEEDED(wicStream->InitializeFromMemory(bmp.data(), static_cast<DWORD>(bmp.size()))) &&
            SUCCEEDED(factory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame))) {
            encodeWicBitmapToPng(factory.Get(), frame.Get(), out);
        }
    }
    if (out.empty() && hbmp) {
        ComPtr<IWICBitmap> wicBmp;
        if (SUCCEEDED(factory->CreateBitmapFromHBITMAP(hbmp, nullptr, WICBitmapIgnoreAlpha, &wicBmp))) {
            encodeWicBitmapToPng(factory.Get(), wicBmp.Get(), out);
        }
    }
    return out;
}

} // namespace

namespace transfer_detail {

ClipboardTextStatus decodeBoundedUtf16ToUtf8(const wchar_t* wptr, size_t maxWchars,
                                             size_t maxUtf8Bytes, std::string& out) {
    out.clear();
    if (!wptr || maxWchars == 0) return ClipboardTextStatus::Empty;
    const size_t scanLimit = std::min<size_t>(maxWchars, maxUtf8Bytes + 1);
    const size_t wlen = wcsnlen(wptr, scanLimit);
    if (wlen == 0) return ClipboardTextStatus::Empty;
    if (wlen > maxUtf8Bytes) return ClipboardTextStatus::TooLarge;
    const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, wptr, static_cast<int>(wlen), nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return ClipboardTextStatus::Empty;
    if (static_cast<size_t>(utf8Len) > maxUtf8Bytes) return ClipboardTextStatus::TooLarge;
    out.resize(static_cast<size_t>(utf8Len));
    const int written = WideCharToMultiByte(CP_UTF8, 0, wptr, static_cast<int>(wlen), out.data(), utf8Len, nullptr, nullptr);
    if (written <= 0) {
        out.clear();
        return ClipboardTextStatus::Empty;
    }
    out.resize(static_cast<size_t>(written));
    return ClipboardTextStatus::Ok;
}

} // namespace transfer_detail

void Transfer::syncSequence() {
    std::lock_guard lock(mutex_);
    lastSeq_ = GetClipboardSequenceNumber();
}

std::string Transfer::clipboardText() const {
    auto clip = acquireClipboard(clipboardMutex_);
    if (!clip) return {};
    if (isConcealedClipboard()) return {};
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return {};
    std::string text;
    if (readBoundedClipboardText(GetClipboardData(CF_UNICODETEXT), text) != ClipboardTextStatus::Ok) {
        return {};
    }
    return text;
}

bool Transfer::setClipboardText(const std::string& text, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (text.size() > kMaxClipboardTextBytes)
        return fail("Clipboard text exceeds 2 MB limit.");
    auto wide = i18n::toWide(text);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    ScopedHGlobal mem(GlobalAlloc(GMEM_MOVEABLE, bytes));
    if (!mem) return fail("Clipboard memory allocation failed.");
    if (void* ptr = GlobalLock(mem.h)) {
        std::memcpy(ptr, wide.c_str(), bytes);
        GlobalUnlock(mem.h);
    } else {
        return fail("Clipboard memory lock failed.");
    }
    ClipboardOwner owner;
    if (!owner.hwnd) return fail("Windows clipboard is busy.");
    auto clip = acquireClipboard(clipboardMutex_, owner.hwnd);
    if (!clip) return fail("Windows clipboard is busy.");
    if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, mem.h)) {
        return fail("Failed to write clipboard text.");
    }
    mem.release();
    {
        std::lock_guard lock(mutex_);
        lastSeq_ = GetClipboardSequenceNumber();
    }
    return true;
}

bool Transfer::setClipboardHtml(const std::string& html, const std::string& text, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    if (html.size() > kMaxClipboardTextBytes || text.size() > kMaxClipboardTextBytes ||
        html.size() + text.size() > kMaxClipboardTextBytes) {
        return fail("Clipboard content exceeds 2 MB limit.");
    }
    if (html.empty()) {
        return setClipboardText(text, err);
    }
    const UINT htmlFmt = RegisterClipboardFormatW(L"HTML Format");
    if (htmlFmt == 0) return fail("Failed to register HTML clipboard format.");

    const std::string cfHtml = formatCfHtml(html);
    ScopedHGlobal htmlMem(GlobalAlloc(GMEM_MOVEABLE, cfHtml.size() + 1));
    if (!htmlMem) return fail("Clipboard memory allocation failed.");
    if (void* ptr = GlobalLock(htmlMem.h)) {
        std::memcpy(ptr, cfHtml.c_str(), cfHtml.size() + 1);
        GlobalUnlock(htmlMem.h);
    } else {
        return fail("Clipboard memory lock failed.");
    }

    ScopedHGlobal textMem;
    if (!text.empty()) {
        auto wide = i18n::toWide(text);
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        textMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, bytes));
        if (!textMem) return fail("Clipboard memory allocation failed.");
        if (void* ptr = GlobalLock(textMem.h)) {
            std::memcpy(ptr, wide.c_str(), bytes);
            GlobalUnlock(textMem.h);
        } else {
            return fail("Clipboard memory lock failed.");
        }
    }

    ClipboardOwner owner;
    if (!owner.hwnd) return fail("Windows clipboard is busy.");
    auto clip = acquireClipboard(clipboardMutex_, owner.hwnd);
    if (!clip) {
        return fail("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        return fail("Failed to empty clipboard.");
    }
    if (!SetClipboardData(htmlFmt, htmlMem.h)) {
        std::lock_guard lock(mutex_);
        lastSeq_ = GetClipboardSequenceNumber();
        return fail("Failed to write clipboard HTML.");
    }
    htmlMem.release();
    if (textMem) {
        if (SetClipboardData(CF_UNICODETEXT, textMem.h)) {
            textMem.release();
        }
    }
    {
        std::lock_guard lock(mutex_);
        lastSeq_ = GetClipboardSequenceNumber();
    }
    return true;
}

bool Transfer::setClipboardFiles(const std::vector<std::string>& filenames, std::string* err) {
    auto fail = [&](const char* msg) { if (err) *err = msg; return false; };
    std::wstring dir;
    if (fixtureDirectory_.empty()) {
        if (!clipboardTempDir(dir, err)) return false;
    } else {
        dir = fixtureDirectory_;
    }
    std::vector<std::wstring> paths;
    paths.reserve(filenames.size());
    size_t totalChars = 1; // trailing double-null terminator
    DecodedClipboardImage decodedImg;
    {
        SessionUserImpersonation impersonate(/*requireInService=*/fixtureDirectory_.empty());
        if (!impersonate.ok) {
            if (err) *err = impersonate.error.empty() ? "Active user session unavailable for clipboard file access." : impersonate.error;
            return false;
        }
        if (isReparsePoint(dir)) return fail("Invalid clipboard directory.");
        for (const auto& raw : filenames) {
            auto segs = transfer_path::parseSafeRelativePath(raw, /*percentDecode=*/false);
            if (!segs) continue;
            std::wstring cur = dir;
            bool valid = true;
            for (size_t i = 0; i < segs->size(); ++i) {
                cur = fs::join(cur, i18n::toWide((*segs)[i]));
                DWORD attrs = GetFileAttributesW(cur.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    valid = false;
                    break;
                }
                if (i + 1 < segs->size()) {
                    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                        valid = false;
                        break;
                    }
                } else {
                    const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const bool isReg = (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE)) == 0;
                    if (!isDir && !isReg) {
                        valid = false;
                        break;
                    }
                }
            }
            if (!valid) continue;
            totalChars += cur.size() + 1;
            paths.push_back(std::move(cur));
        }
        if (paths.empty()) return fail("No valid clipboard files.");

        // For a single image, also prepare PNG and CF_DIBV5 clipboard formats under user impersonation.
        if (paths.size() == 1 && fs::isRegularFile(paths[0]) && isImageExtension(paths[0])) {
            decodedImg = prepareClipboardImage(paths[0]);
        }
    }

    const size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    ScopedHGlobal dropMem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes));
    if (!dropMem) return fail("Clipboard memory allocation failed.");
    if (auto* df = static_cast<DROPFILES*>(GlobalLock(dropMem.h))) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(DROPFILES));
        for (const auto& p : paths) {
            std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            dst += p.size() + 1;
        }
        *dst = L'\0';
        GlobalUnlock(dropMem.h);
    } else {
        return fail("Clipboard memory lock failed.");
    }

    const UINT dropEffectFmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    ScopedHGlobal dropEffectMem;
    if (dropEffectFmt != 0) {
        dropEffectMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)));
        if (dropEffectMem) {
            if (auto* effect = static_cast<DWORD*>(GlobalLock(dropEffectMem.h))) {
                *effect = DROPEFFECT_COPY;
                GlobalUnlock(dropEffectMem.h);
            } else {
                dropEffectMem = ScopedHGlobal{};
            }
        }
    }

    if (fixtureDirectory_.empty()) syncThreadInputDesktop();
    ClipboardOwner owner;
    if (!owner.hwnd) return fail("Windows clipboard is busy.");
    auto clip = acquireClipboard(clipboardMutex_, owner.hwnd);
    if (!clip) {
        return fail("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        return fail("Failed to empty clipboard.");
    }
    // Publish PNG and CF_DIBV5 before CF_HDROP and CFSTR_PREFERREDDROPEFFECT.
    if (decodedImg.png && decodedImg.pngFormat != 0) {
        if (SetClipboardData(decodedImg.pngFormat, decodedImg.png.h)) decodedImg.png.release();
    }
    if (decodedImg.dibv5) {
        if (SetClipboardData(CF_DIBV5, decodedImg.dibv5.h)) decodedImg.dibv5.release();
    }
    if (!SetClipboardData(CF_HDROP, dropMem.h)) {
        std::lock_guard lock(mutex_);
        lastSeq_ = GetClipboardSequenceNumber();
        return fail("Failed to write clipboard files.");
    }
    dropMem.release();
    if (dropEffectFmt != 0 && dropEffectMem) {
        if (SetClipboardData(dropEffectFmt, dropEffectMem.h)) dropEffectMem.release();
    }
    {
        std::lock_guard lock(mutex_);
        lastSeq_ = GetClipboardSequenceNumber();
    }
    return true;
}

std::optional<std::vector<uint8_t>> Transfer::registerClipboardFiles(const std::vector<std::wstring>& paths) {
    constexpr size_t kMaxClipboardExportFiles = 16;
    constexpr size_t kMaxDownloadEntries = 64;
    struct ExportedFile {
        std::wstring path;
        std::string name;
        std::string token;
        uint64_t size = 0;
    };
    std::vector<ExportedFile> exported;
    exported.reserve(std::min<size_t>(paths.size(), kMaxClipboardExportFiles));
    {
        SessionUserImpersonation impersonate(/*requireInService=*/fixtureDirectory_.empty());
        if (!impersonate.ok) return std::nullopt;
        for (const auto& path : paths) {
            if (exported.size() >= kMaxClipboardExportFiles) break;
            uint64_t sz = 0;
            if (fs::isRegularFile(path) && fs::fileSize(path, sz) && sz > 0) {
                exported.push_back(ExportedFile{
                    path,
                    i18n::toUtf8(fs::filename(path)),
                    randomToken(),
                    sz,
                });
            }
        }
    }
    if (exported.empty()) return std::nullopt;
    {
        std::lock_guard lock(mutex_);
        for (const auto& item : exported) {
            while (downloads_.size() >= kMaxDownloadEntries) {
                downloads_.erase(downloads_.begin());
            }
            downloads_.emplace_back(item.token, DownloadEntry{item.path, item.name});
        }
    }
    const size_t count = std::min<size_t>(exported.size(), 32u);
    std::vector<uint8_t> frame;
    frame.reserve(3u + count * 64u);
    frame.push_back(0x13u);
    appendLE16(frame, static_cast<uint16_t>(count));
    for (size_t i = 0; i < count; ++i) {
        const auto& item = exported[i];
        const size_t tokenLen = std::min<size_t>(item.token.size(), 0xFFFFu);
        const size_t nameLen = std::min<size_t>(item.name.size(), 0xFFFFu);
        appendLE64(frame, item.size);
        appendLE16(frame, static_cast<uint16_t>(tokenLen));
        frame.insert(frame.end(), item.token.data(), item.token.data() + tokenLen);
        appendLE16(frame, static_cast<uint16_t>(nameLen));
        frame.insert(frame.end(), item.name.data(), item.name.data() + nameLen);
    }
    return frame;
}

std::optional<std::vector<uint8_t>> Transfer::registerClipboardImage(const std::vector<uint8_t>& png) {
    if (png.empty() || png.size() > kMaxEncodedClipboardImageBytes) return std::nullopt;
    std::wstring tempDir;
    if (!clipboardTempDir(tempDir)) return std::nullopt;
    const std::string token = randomToken();
    const std::wstring path = fs::join(tempDir, L"img-" + i18n::toWide(token) + L".png");
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    size_t offset = 0;
    bool ok = true;
    while (offset < png.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(png.size() - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, png.data() + offset, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        offset += written;
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(path.c_str());
        return std::nullopt;
    }
    constexpr size_t kMaxDownloadEntries = 64;
    const std::string name = "clipboard.png";
    {
        std::lock_guard lock(mutex_);
        while (downloads_.size() >= kMaxDownloadEntries) {
            downloads_.erase(downloads_.begin());
        }
        downloads_.emplace_back(token, DownloadEntry{path, name});
    }
    std::vector<uint8_t> frame;
    frame.reserve(13u + token.size() + name.size());
    frame.push_back(0x16u);
    appendLE64(frame, static_cast<uint64_t>(png.size()));
    appendLE16(frame, static_cast<uint16_t>(token.size()));
    frame.insert(frame.end(), token.data(), token.data() + token.size());
    appendLE16(frame, static_cast<uint16_t>(name.size()));
    frame.insert(frame.end(), name.data(), name.data() + name.size());
    return frame;
}

std::optional<std::vector<uint8_t>> Transfer::pollClipboard() {
    {
        std::lock_guard lock(mutex_);
        if (GetClipboardSequenceNumber() == lastSeq_) return std::nullopt;
    }

    auto clip = acquireClipboard(clipboardMutex_);
    if (!clip) return std::nullopt;
    {
        std::lock_guard lock(mutex_);
        const DWORD seq = GetClipboardSequenceNumber();
        if (seq == lastSeq_) return std::nullopt;
        lastSeq_ = seq;
    }

    if (isConcealedClipboard()) {
        return std::nullopt;
    }

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        std::vector<std::wstring> dropPaths;
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            extractDropPaths(static_cast<HDROP>(h), dropPaths, 64);
        }
        if (!dropPaths.empty()) {
            clip.reset();
            if (auto evt = registerClipboardFiles(dropPaths)) return evt;
            return makeClipboardRichFrame();
        }
    }

    static const UINT kFmtPng = RegisterClipboardFormatW(L"PNG");
    static const UINT kFmtJfif = RegisterClipboardFormatW(L"JFIF");
    static const UINT kFmtGif = RegisterClipboardFormatW(L"GIF");
    static const UINT kFmtImagePng = RegisterClipboardFormatW(L"image/png");
    static const UINT kFmtImageJpeg = RegisterClipboardFormatW(L"image/jpeg");
    static const UINT kFmtHtml = RegisterClipboardFormatW(L"HTML Format");

    const bool hasImage =
        IsClipboardFormatAvailable(CF_DIB) ||
        IsClipboardFormatAvailable(CF_DIBV5) ||
        IsClipboardFormatAvailable(CF_BITMAP) ||
        IsClipboardFormatAvailable(CF_ENHMETAFILE) ||
        (kFmtPng != 0 && IsClipboardFormatAvailable(kFmtPng)) ||
        (kFmtJfif != 0 && IsClipboardFormatAvailable(kFmtJfif)) ||
        (kFmtGif != 0 && IsClipboardFormatAvailable(kFmtGif)) ||
        (kFmtImagePng != 0 && IsClipboardFormatAvailable(kFmtImagePng)) ||
        (kFmtImageJpeg != 0 && IsClipboardFormatAvailable(kFmtImageJpeg));

    if (hasImage) {
        auto png = extractOpenClipboardImagePng();
        clip.reset();
        if (!png.empty()) {
            if (auto evt = registerClipboardImage(png)) return evt;
        }
        return makeClipboardRichFrame();
    }

    bool htmlHasMedia = false;
    if (!hasImage && kFmtHtml != 0 && IsClipboardFormatAvailable(kFmtHtml)) {
        if (HANDLE h = GetClipboardData(kFmtHtml)) {
            const SIZE_T maxBytes = GlobalSize(h);
            if (maxBytes > 0) {
                if (const auto* ptr = static_cast<const char*>(GlobalLock(h))) {
                    const size_t len = strnlen(ptr, std::min<size_t>(maxBytes, kMaxClipboardTextBytes));
                    htmlHasMedia = (len == kMaxClipboardTextBytes) || htmlContainsMedia(std::string_view(ptr, len));
                    GlobalUnlock(h);
                }
            }
        }
    }

    std::string text;
    bool hasText = false;
    bool textTooLarge = false;
    if (!hasImage && !htmlHasMedia && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        const auto status = readBoundedClipboardText(GetClipboardData(CF_UNICODETEXT), text);
        if (status == ClipboardTextStatus::TooLarge) {
            textTooLarge = true;
        } else if (status == ClipboardTextStatus::Ok) {
            hasText = !text.empty();
        }
    }

    const int formatCount = CountClipboardFormats();
    const bool hasOwner = GetClipboardOwner() != nullptr;
    const bool hasOpaqueFormat = EnumClipboardFormats(0) != 0;
    clip.reset();

    bool isSys = false;
    if (fixtureDirectory_.empty() && isLocalSystemProcess(isSys) && isSys &&
        !hasImage && !htmlHasMedia && !hasText && !textTooLarge &&
        (hasOwner || hasOpaqueFormat || formatCount > 0)) {
        const auto desktop = checkThreadInputDesktop();
        if (desktop.lastError == ERROR_SUCCESS && (desktop.attachedToInput || desktop.mismatch) && !desktop.isSecure) {
            auto probe = readUserSessionClipboardFiles();
            if (!probe.paths.empty()) {
                if (auto evt = registerClipboardFiles(probe.paths)) return evt;
                return makeClipboardRichFrame();
            }
            if (probe.hasRichFormats) {
                return makeClipboardRichFrame();
            }
        }
    }

    if (hasImage || htmlHasMedia || textTooLarge || (formatCount > 0 && !hasText)) {
        return makeClipboardRichFrame();
    }

    if (hasText && text.size() <= kMaxClipboardTextBytes) {
        std::vector<uint8_t> frame;
        if (text.size() <= kMaxInlineClipboardBytes) {
            frame.reserve(6u + text.size());
            frame.push_back(0x12u);
            frame.push_back(0u);
            appendLE32(frame, static_cast<uint32_t>(text.size()));
            frame.insert(frame.end(), text.data(), text.data() + text.size());
        } else {
            frame.reserve(6u);
            frame.push_back(0x12u);
            frame.push_back(1u);
            appendLE32(frame, 0u);
        }
        return frame;
    }

    return std::nullopt;
}

} // namespace tv

// Native viewer clipboard C ABI (used by CraniBox desktop gateway on Windows)
extern "C" {

void cb_clipboard_free(uint8_t* ptr) {
    std::free(ptr);
}

static bool cbAllocCopy(const void* src, size_t len, uint8_t** outPtr, size_t* outLen) {
    if (!outPtr || !outLen) return false;
    if (!src || len == 0) {
        *outPtr = nullptr;
        *outLen = 0;
        return true;
    }
    auto* buf = static_cast<uint8_t*>(std::malloc(len));
    if (!buf) return false;
    std::memcpy(buf, src, len);
    *outPtr = buf;
    *outLen = len;
    return true;
}

static std::mutex gViewerClipMu;

int cb_clipboard_read(
    int32_t* outKind,
    uint64_t* outSeq,
    uint8_t** outData,
    size_t* outLen,
    uint8_t** outExtra,
    size_t* outExtraLen
) {
    using namespace tv;
    if (outKind) *outKind = 0;
    if (outSeq) *outSeq = GetClipboardSequenceNumber();
    if (outData) *outData = nullptr;
    if (outLen) *outLen = 0;
    if (outExtra) *outExtra = nullptr;
    if (outExtraLen) *outExtraLen = 0;

    auto clip = acquireClipboard(gViewerClipMu);
    if (!clip) return -1;
    if (outSeq) *outSeq = GetClipboardSequenceNumber();
    if (isConcealedClipboard()) return 0;

    // 1. Copied files/folders (CF_HDROP)
    if (IsClipboardFormatAvailable(CF_HDROP)) {
        std::vector<std::wstring> paths;
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            transfer_detail::extractDropPaths(static_cast<HDROP>(h), paths, 64);
        }
        if (!paths.empty()) {
            std::string joined;
            for (const auto& p : paths) {
                std::string u8 = i18n::toUtf8(p);
                if (!u8.empty()) {
                    joined.append(u8);
                    joined.push_back('\0');
                }
            }
            if (!joined.empty()) {
                if (!cbAllocCopy(joined.data(), joined.size(), outData, outLen)) return -1;
                if (outKind) *outKind = 3;
                return 0;
            }
        }
    }

    // 2. Copied image
    auto png = extractOpenClipboardImagePng();
    if (!png.empty()) {
        if (!cbAllocCopy(png.data(), png.size(), outData, outLen)) return -1;
        if (outKind) *outKind = 2;
        return 0;
    }

    // 3. Text
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        std::string text;
        if (readBoundedClipboardText(GetClipboardData(CF_UNICODETEXT), text) == transfer_detail::ClipboardTextStatus::Ok && !text.empty()) {
            if (!cbAllocCopy(text.data(), text.size(), outData, outLen)) return -1;
            if (outKind) *outKind = 1;
            return 0;
        }
    }
    return 0;
}

int cb_clipboard_write_text(
    const uint8_t* textPtr,
    size_t textLen,
    const uint8_t* htmlPtr,
    size_t htmlLen,
    uint64_t* outSeq
) {
    using namespace tv;
    if (textLen > Transfer::kMaxClipboardTextBytes || htmlLen > Transfer::kMaxClipboardTextBytes) return -1;
    std::string text = (textPtr && textLen > 0) ? std::string(reinterpret_cast<const char*>(textPtr), textLen) : std::string{};
    std::string html = (htmlPtr && htmlLen > 0) ? std::string(reinterpret_cast<const char*>(htmlPtr), htmlLen) : std::string{};

    std::wstring wide = i18n::toWide(text);
    ScopedHGlobal textMem(GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t)));
    if (!textMem) return -1;
    if (void* p = GlobalLock(textMem.h)) {
        std::memcpy(p, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(textMem.h);
    } else return -1;

    UINT htmlFmt = 0;
    ScopedHGlobal htmlMem;
    if (!html.empty()) {
        htmlFmt = RegisterClipboardFormatW(L"HTML Format");
        if (htmlFmt != 0) {
            std::string cfHtml = formatCfHtml(html);
            if (!cfHtml.empty()) {
                htmlMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, cfHtml.size() + 1));
                if (htmlMem) {
                    if (void* p = GlobalLock(htmlMem.h)) {
                        std::memcpy(p, cfHtml.c_str(), cfHtml.size() + 1);
                        GlobalUnlock(htmlMem.h);
                    } else htmlMem = ScopedHGlobal{};
                }
            }
        }
    }

    ClipboardOwner owner;
    if (!owner.hwnd) return -1;
    auto clip = acquireClipboard(gViewerClipMu, owner.hwnd);
    if (!clip || !EmptyClipboard()) return -1;
    if (htmlFmt != 0 && htmlMem && SetClipboardData(htmlFmt, htmlMem.h)) htmlMem.release();
    if (!SetClipboardData(CF_UNICODETEXT, textMem.h)) return -1;
    textMem.release();
    if (outSeq) *outSeq = GetClipboardSequenceNumber();
    return 0;
}

int cb_clipboard_write_image(const uint8_t* pngPtr, size_t pngLen, uint64_t* outSeq) {
    using namespace tv;
    if (!pngPtr || pngLen == 0 || pngLen > kMaxEncodedClipboardImageBytes) return -1;
    std::vector<BYTE> encoded(pngPtr, pngPtr + pngLen);
    auto decoded = prepareClipboardImageFromBytes(encoded);
    if (!decoded.dibv5 && !decoded.png) return -1;

    ClipboardOwner owner;
    if (!owner.hwnd) return -1;
    auto clip = acquireClipboard(gViewerClipMu, owner.hwnd);
    if (!clip || !EmptyClipboard()) return -1;
    bool wrote = false;
    if (decoded.png && decoded.pngFormat != 0 && SetClipboardData(decoded.pngFormat, decoded.png.h)) {
        decoded.png.release();
        wrote = true;
    }
    if (decoded.dibv5 && SetClipboardData(CF_DIBV5, decoded.dibv5.h)) {
        decoded.dibv5.release();
        wrote = true;
    }
    if (!wrote) return -1;
    if (outSeq) *outSeq = GetClipboardSequenceNumber();
    return 0;
}

int cb_clipboard_write_files(const uint8_t* pathsPtr, size_t pathsLen, uint64_t* outSeq) {
    using namespace tv;
    if (!pathsPtr || pathsLen == 0) return -1;
    std::vector<std::wstring> paths;
    size_t pos = 0;
    while (pos < pathsLen && paths.size() < 64) {
        size_t end = pos;
        while (end < pathsLen && pathsPtr[end] != 0) ++end;
        if (end > pos) {
            std::string u8(reinterpret_cast<const char*>(pathsPtr + pos), end - pos);
            std::wstring w = i18n::toWide(u8);
            if (!w.empty()) paths.push_back(std::move(w));
        }
        pos = end + 1;
    }
    if (paths.empty()) return -1;

    size_t totalChars = 1;
    for (const auto& p : paths) totalChars += p.size() + 1;
    DecodedClipboardImage decodedImg;
    if (paths.size() == 1 && fs::isRegularFile(paths[0]) && isImageExtension(paths[0])) {
        decodedImg = prepareClipboardImage(paths[0]);
    }
    const size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    ScopedHGlobal dropMem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes));
    if (!dropMem) return -1;
    if (auto* df = static_cast<DROPFILES*>(GlobalLock(dropMem.h))) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(DROPFILES));
        for (const auto& p : paths) {
            std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            dst += p.size() + 1;
        }
        *dst = L'\0';
        GlobalUnlock(dropMem.h);
    } else return -1;

    const UINT dropEffectFmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    ScopedHGlobal dropEffectMem;
    if (dropEffectFmt != 0) {
        dropEffectMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD)));
        if (dropEffectMem) {
            if (auto* effect = static_cast<DWORD*>(GlobalLock(dropEffectMem.h))) {
                *effect = DROPEFFECT_COPY;
                GlobalUnlock(dropEffectMem.h);
            } else dropEffectMem = ScopedHGlobal{};
        }
    }

    ClipboardOwner owner;
    if (!owner.hwnd) return -1;
    auto clip = acquireClipboard(gViewerClipMu, owner.hwnd);
    if (!clip || !EmptyClipboard()) return -1;
    if (decodedImg.png && decodedImg.pngFormat != 0 && SetClipboardData(decodedImg.pngFormat, decodedImg.png.h)) {
        decodedImg.png.release();
    }
    if (decodedImg.dibv5 && SetClipboardData(CF_DIBV5, decodedImg.dibv5.h)) {
        decodedImg.dibv5.release();
    }
    if (!SetClipboardData(CF_HDROP, dropMem.h)) return -1;
    dropMem.release();
    if (dropEffectFmt != 0 && dropEffectMem && SetClipboardData(dropEffectFmt, dropEffectMem.h)) {
        dropEffectMem.release();
    }
    if (outSeq) *outSeq = GetClipboardSequenceNumber();
    return 0;
}

} // extern "C"
