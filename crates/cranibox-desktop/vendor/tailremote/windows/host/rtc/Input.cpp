#include "Input.h"
#include "media/DesktopSync.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>

namespace tv {
namespace {
constexpr uint8_t kPauseSlot = 0xFEu;
constexpr uint8_t kHangulSlot = 0x7Fu;
constexpr uint8_t kHanjaSlot = 0xFFu;
constexpr double kMagnifyWheelScale = 600.0;

bool syncDesktop(bool force = false) {
    thread_local auto lastSync = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (!force && lastSync.time_since_epoch().count() != 0 &&
        now - lastSync < std::chrono::milliseconds(500)) {
        return false;
    }
    lastSync = now;
    return syncThreadInputDesktop();
}

// Encodes an IBM PC AT Set-1 physical scan code in 1 byte (0 = unmapped):
// bits 0..6 = scan code (0x01..0x7E), bit 7 (0x80) = extended E0 prefix.
// Reserved slots 0x7F, 0xFE, and 0xFF map to VK_HANGUL, VK_PAUSE, and VK_HANJA.
uint8_t scanCode(std::string_view code) {
    if (code.size() == 4 && code.starts_with("Key") && code[3] >= 'A' && code[3] <= 'Z') {
        static constexpr uint8_t kLetterScans[26] = {
            0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
            0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C,
        };
        return kLetterScans[code[3] - 'A'];
    }
    if (code.size() == 6 && code.starts_with("Digit") && code[5] >= '0' && code[5] <= '9') {
        return code[5] == '0' ? uint8_t(0x0Bu) : static_cast<uint8_t>(0x02u + (code[5] - '1'));
    }
    if (code.size() == 7 && code.starts_with("Numpad") && code[6] >= '0' && code[6] <= '9') {
        static constexpr uint8_t kNumpadDigitScans[10] = {
            0x52, 0x4F, 0x50, 0x51, 0x4B, 0x4C, 0x4D, 0x47, 0x48, 0x49,
        };
        return kNumpadDigitScans[code[6] - '0'];
    }
    if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F' && code[1] >= '1' && code[1] <= '9') {
        int n = code[1] - '0';
        if (code.size() == 3) {
            if (code[2] < '0' || code[2] > '9') return 0;
            n = n * 10 + (code[2] - '0');
        }
        if (n >= 1 && n <= 24) {
            static constexpr uint8_t kFuncScans[24] = {
                0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x57, 0x58,
                0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x76,
            };
            return kFuncScans[n - 1];
        }
    }
    struct ScanEntry { std::string_view name; uint8_t encoded; };
    static constexpr ScanEntry keys[] = {
        {"Escape", 0x01}, {"Minus", 0x0C}, {"Equal", 0x0D}, {"Backspace", 0x0E}, {"Tab", 0x0F},
        {"BracketLeft", 0x1A}, {"BracketRight", 0x1B}, {"Enter", 0x1C}, {"ControlLeft", 0x1D},
        {"Semicolon", 0x27}, {"Quote", 0x28}, {"Backquote", 0x29}, {"ShiftLeft", 0x2A},
        {"Backslash", 0x2B}, {"IntlHash", 0x2B}, {"Comma", 0x33}, {"Period", 0x34},
        {"Slash", 0x35}, {"ShiftRight", 0x36}, {"NumpadMultiply", 0x37}, {"AltLeft", 0x38},
        {"Space", 0x39}, {"CapsLock", 0x3A}, {"NumLock", 0x45}, {"Pause", kPauseSlot}, {"ScrollLock", 0x46},
        {"NumpadSubtract", 0x4A}, {"NumpadAdd", 0x4E}, {"NumpadDecimal", 0x53},
        {"IntlBackslash", 0x56}, {"NumpadEqual", 0x59}, {"KanaMode", 0x70}, {"IntlRo", 0x73},
        {"Convert", 0x79}, {"NonConvert", 0x7B}, {"IntlYen", 0x7D}, {"NumpadComma", 0x7E},
        {"Lang1", kHangulSlot}, {"Lang2", kHanjaSlot},
        // Extended (E0-prefixed) keys: bit 7 set
        {"MediaTrackPrevious", 0x90}, {"MediaTrackNext", 0x99}, {"NumpadEnter", 0x9C},
        {"ControlRight", 0x9D}, {"AudioVolumeMute", 0xA0}, {"MediaPlayPause", 0xA2},
        {"MediaStop", 0xA4}, {"AudioVolumeDown", 0xAE}, {"AudioVolumeUp", 0xB0},
        {"NumpadDivide", 0xB5},
        {"PrintScreen", 0xB7}, {"AltRight", 0xB8}, {"Home", 0xC7},
        {"ArrowUp", 0xC8}, {"PageUp", 0xC9}, {"ArrowLeft", 0xCB}, {"ArrowRight", 0xCD},
        {"End", 0xCF}, {"ArrowDown", 0xD0}, {"PageDown", 0xD1}, {"Insert", 0xD2},
        {"Delete", 0xD3}, {"MetaLeft", 0xDB}, {"MetaRight", 0xDC}, {"ContextMenu", 0xDD},
    };
    for (const auto& entry : keys) {
        if (entry.name == code) return entry.encoded;
    }
    return 0;
}
constexpr unsigned kMouseButtonCount = TR_WIRE_MOUSE_BUTTON_COUNT;
constexpr DWORD downFlags[kMouseButtonCount] = {
    MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XDOWN,
};
constexpr DWORD upFlags[kMouseButtonCount] = {
    MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_XUP, MOUSEEVENTF_XUP,
};
constexpr DWORD buttonData[kMouseButtonCount] = {0, 0, 0, XBUTTON1, XBUTTON2};

LONG normCoord(double norm, LONG lo, LONG hi, int origin, int extent) {
    const double clamped = tr_wire_clamp_norm(norm);
    const double span = (hi > lo) ? static_cast<double>(hi - lo - 1) : 0.0;
    const double pixel = static_cast<double>(lo) + clamped * std::max(0.0, span);
    const double vOrigin = static_cast<double>(GetSystemMetrics(origin));
    const double vExtent = static_cast<double>(std::max(1, GetSystemMetrics(extent)));
    const double rawMapped = ((pixel - vOrigin) + 0.5) * 65536.0 / vExtent;
    const double mapped = tr_wire_f64_finite(rawMapped) ? std::clamp(rawMapped, 0.0, 65535.0) : 0.0;
    return static_cast<LONG>(std::lround(mapped));
}

LONG stepAxis(double& acc, double delta) {
    if (!tr_wire_f64_finite(delta)) return 0;
    if (!tr_wire_f64_finite(acc)) acc = 0.0;
    constexpr double kEps = 1e-5;
    const double clamped = std::clamp(delta, -2000.0, 2000.0);
    if ((acc > 0.0 && clamped < 0.0) || (acc < 0.0 && clamped > 0.0)) {
        acc = 0.0;
    }
    acc = std::clamp(acc + clamped, -2000.0, 2000.0);
    const auto whole = static_cast<LONG>(std::trunc(acc + (acc >= 0.0 ? kEps : -kEps)));
    if (whole != 0) {
        acc -= static_cast<double>(whole);
        if (std::abs(acc) < kEps) acc = 0.0;
    }
    return whole;
}
}

const tr_input_state_ops_t Input::kStateOps = {
    &Input::onStateKey,
    &Input::onStateMouseButton,
    nullptr,
};

void Input::onStateKey(void* ctx, uint8_t key, bool down) {
    static_cast<Input*>(ctx)->sendKey(key, !down);
}

void Input::onStateMouseButton(void* ctx, uint8_t button, bool down) {
    if (button >= kMouseButtonCount) return;
    static_cast<Input*>(ctx)->mouse(down ? downFlags[button] : upFlags[button], 0, 0, buttonData[button]);
}

void Input::sendInputs(UINT count, INPUT* events) {
    if (sink_) {
        sink_(sinkCtx_, count, events);
        return;
    }
    if (SendInput(count, events, sizeof(INPUT)) == 0) {
        if (syncDesktop(true)) {
            stylus_.notifyDesktopChanged();
        }
        SendInput(count, events, sizeof(INPUT));
    }
}

void Input::mouse(DWORD flags, LONG x, LONG y, DWORD data) {
    INPUT e{};
    e.type = INPUT_MOUSE;
    e.mi = {x, y, data, flags, 0, 0};
    sendInputs(1, &e);
}

void Input::sendKey(uint8_t encoded, bool up) {
    INPUT e{};
    e.type = INPUT_KEYBOARD;
    if (encoded == kPauseSlot || encoded == kHangulSlot || encoded == kHanjaSlot) {
        e.ki.wVk = encoded == kPauseSlot ? VK_PAUSE : (encoded == kHangulSlot ? VK_HANGUL : VK_HANJA);
        e.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0u;
    } else {
        e.ki.wScan = static_cast<WORD>(encoded & 0x7Fu);
        e.ki.dwFlags = KEYEVENTF_SCANCODE
            | ((encoded & 0x80u) ? KEYEVENTF_EXTENDEDKEY : 0u)
            | (up ? KEYEVENTF_KEYUP : 0u);
    }
    sendInputs(1, &e);
}

void Input::handleKey(std::string_view code, bool down) {
    const uint8_t encoded = scanCode(code);
    if (!encoded) return;
    tr_input_state_key(&state_, encoded, down, &kStateOps, this);
}

void Input::handleWheel(double dxRaw, double dyRaw) {
    if (!tr_wire_f64_finite(dxRaw) || !tr_wire_f64_finite(dyRaw)) return;
    const LONG dy = stepAxis(wheelY_, -dyRaw);
    const LONG dx = stepAxis(wheelX_, dxRaw);
    if (dy) mouse(MOUSEEVENTF_WHEEL, 0, 0, static_cast<DWORD>(dy));
    if (dx) mouse(MOUSEEVENTF_HWHEEL, 0, 0, static_cast<DWORD>(dx));
}

void Input::handleMagnify(uint8_t phase, bool hasPos, double x, double y, double amount) {
    if (phase == TR_WIRE_MAGNIFY_END) {
        tr_input_state_magnify(&state_, phase, &kStateOps, this);
        magnifyAccum_ = 0.0;
        return;
    }
    if (phase != TR_WIRE_MAGNIFY_BEGIN && phase != TR_WIRE_MAGNIFY_CHANGE) return;
    if (hasPos && tr_wire_f64_finite(x) && tr_wire_f64_finite(y)) {
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            normCoord(x, bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            normCoord(y, bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
    }
    if (phase == TR_WIRE_MAGNIFY_BEGIN) {
        magnifyAccum_ = 0.0;
    }
    tr_input_state_magnify(&state_, phase, &kStateOps, this);
    if (tr_wire_f64_finite(amount) && amount != 0.0) {
        const double scaled = std::clamp(amount, -4.0, 4.0) * kMagnifyWheelScale;
        const LONG delta = stepAxis(magnifyAccum_, scaled);
        if (delta) mouse(MOUSEEVENTF_WHEEL, 0, 0, static_cast<DWORD>(delta));
    }
}

void Input::setBounds(RECT bounds) {
    std::lock_guard lock(mutex_);
    if (!EqualRect(&bounds_, &bounds)) {
        stylus_.release();
        bounds_ = bounds;
    }
}

void Input::receiveBinary(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    if (data[0] == TR_WIRE_OP_PEN) {
        std::lock_guard lock(mutex_);
        if (closed_) return;
        if (!sink_ && syncDesktop()) {
            stylus_.notifyDesktopChanged();
        }
        stylus_.handle(data, len, bounds_);
        return;
    }
    tr_wire_input_t frame;
    if (!tr_wire_parse_input(data, len, &frame)) return;
    std::lock_guard lock(mutex_);
    if (closed_) return;
    if (!sink_ && syncDesktop()) {
        stylus_.notifyDesktopChanged();
    }
    switch (frame.op) {
    case TR_WIRE_OP_MOUSE_MOVE: {
        const auto& m = frame.u.mouse_move;
        if (!tr_input_state_mouse_move(&state_, m.seq, &kStateOps, this)) return;
        if (!stylus_.leaveHoverProximity()) return;
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            normCoord(tr_wire_u16_to_norm(m.x), bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            normCoord(tr_wire_u16_to_norm(m.y), bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        break;
    }
    case TR_WIRE_OP_MOUSE_DOWN:
    case TR_WIRE_OP_MOUSE_UP: {
        const auto& b = frame.u.mouse_button;
        if (!tr_input_state_begin_mouse_button(&state_, b.button, b.seq, &kStateOps, this)) return;
        stylus_.leaveProximity();
        mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
            normCoord(tr_wire_u16_to_norm(b.x), bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
            normCoord(tr_wire_u16_to_norm(b.y), bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        tr_input_state_commit_mouse_button(&state_, b.button, b.down, &kStateOps, this);
        break;
    }
    case TR_WIRE_OP_WHEEL: {
        const auto& w = frame.u.wheel;
        stylus_.leaveProximity();
        if (w.has_coords) {
            mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK,
                normCoord(tr_wire_u16_to_norm(w.x), bounds_.left, bounds_.right, SM_XVIRTUALSCREEN, SM_CXVIRTUALSCREEN),
                normCoord(tr_wire_u16_to_norm(w.y), bounds_.top, bounds_.bottom, SM_YVIRTUALSCREEN, SM_CYVIRTUALSCREEN));
        }
        const double scale = w.is_pixel ? static_cast<double>(WHEEL_DELTA) / 100.0 : 1.0;
        handleWheel(static_cast<double>(w.dx) * scale, static_cast<double>(w.dy) * scale);
        break;
    }
    case TR_WIRE_OP_KEY_DOWN:
    case TR_WIRE_OP_KEY_UP: {
        const auto& k = frame.u.key;
        std::string_view code(reinterpret_cast<const char*>(k.code), k.code_len);
        handleKey(code, k.down);
        break;
    }
    case TR_WIRE_OP_TEXT: {
        const auto& t = frame.u.text;
        const char* textPtr = reinterpret_cast<const char*>(t.utf8);
        const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, textPtr, static_cast<int>(t.byte_len), nullptr, 0);
        if (size <= 0) return;
        std::wstring chars(static_cast<size_t>(size), L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, textPtr, static_cast<int>(t.byte_len), chars.data(), size) <= 0) return;
        for (wchar_t c : chars) {
            INPUT pair[2]{};
            for (auto& event : pair) {
                event.type = INPUT_KEYBOARD;
                event.ki.wScan = c;
                event.ki.dwFlags = KEYEVENTF_UNICODE;
            }
            pair[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            sendInputs(2, pair);
        }
        break;
    }
    case TR_WIRE_OP_MAGNIFY: {
        const auto& m = frame.u.magnify;
        stylus_.leaveProximity();
        handleMagnify(m.phase, m.has_pos,
            tr_wire_u16_to_norm(m.x),
            tr_wire_u16_to_norm(m.y),
            static_cast<double>(m.amount));
        break;
    }
    default:
        break;
    }
}

void Input::releaseLocked() {
    stylus_.release();
    tr_input_state_release_all(&state_, &kStateOps, this);
    wheelX_ = 0.0;
    wheelY_ = 0.0;
    magnifyAccum_ = 0.0;
}
void Input::release() {
    std::lock_guard lock(mutex_);
    releaseLocked();
}
void Input::close() {
    std::lock_guard lock(mutex_);
    closed_ = true;
    releaseLocked();
}
}
