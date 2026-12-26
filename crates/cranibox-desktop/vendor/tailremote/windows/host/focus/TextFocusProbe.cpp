#include "TextFocusProbe.h"
#include "media/WgcTrayBridge.h"
#include <UIAutomation.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>

namespace tv {
namespace {
struct PropertyValue : VARIANT {
    PropertyValue() { VariantInit(this); }
    ~PropertyValue() { VariantClear(this); }
};

TextFocusFrame readTextFocus(RECT bounds, const std::function<bool()>& cancelled) {
    TextFocusFrame frame{0x17, 0, 0, 0, 0, 0};
    if (cancelled()) return frame;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) return frame;
    [&] {
        Microsoft::WRL::ComPtr<IUIAutomation2> automation;
        Microsoft::WRL::ComPtr<IUIAutomationElement> element;
        auto ready = [&](HRESULT result) { return SUCCEEDED(result) && !cancelled(); };
        if (!ready(CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&automation))) ||
            !ready(automation->put_ConnectionTimeout(80)) ||
            !ready(automation->put_TransactionTimeout(80))) return;
        if (!ready(automation->GetFocusedElement(&element))) return;
        if (!element) {
            GUITHREADINFO info{sizeof(info)};
            if (!GetGUIThreadInfo(0, &info) || !info.hwndFocus || cancelled() ||
                !ready(automation->ElementFromHandle(info.hwndFocus, &element))) return;
        }
        if (!element) return;
        PropertyValue text, readonly;
        BOOL password = FALSE;
        CONTROLTYPEID type = 0;
        if (!ready(element->GetCurrentPropertyValue(UIA_IsTextPatternAvailablePropertyId, &text)) ||
            !ready(element->GetCurrentPropertyValueEx(UIA_ValueIsReadOnlyPropertyId, TRUE, &readonly)) ||
            !ready(element->get_CurrentControlType(&type)) ||
            !ready(element->get_CurrentIsPassword(&password))) return;
        bool writable = readonly.vt == VT_BOOL && readonly.boolVal == VARIANT_FALSE;
        Microsoft::WRL::ComPtr<IUnknown> unsupported;
        if (!ready(UiaGetReservedNotSupportedValue(&unsupported))) return;
        if (readonly.vt == VT_UNKNOWN && readonly.punkVal == unsupported.Get() &&
            text.vt == VT_BOOL && text.boolVal) {
            Microsoft::WRL::ComPtr<IUIAutomationTextPattern> pattern;
            Microsoft::WRL::ComPtr<IUIAutomationTextRange> range;
            PropertyValue readOnlyAttribute;
            if (!ready(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) ||
                !ready(pattern->get_DocumentRange(&range)) ||
                !ready(range->GetAttributeValue(UIA_IsReadOnlyAttributeId, &readOnlyAttribute))) return;
            writable = readOnlyAttribute.vt == VT_BOOL && readOnlyAttribute.boolVal == VARIANT_FALSE;
        }
        bool textControl = type == UIA_EditControlTypeId || type == UIA_ComboBoxControlTypeId ||
            (type == UIA_DocumentControlTypeId && text.vt == VT_BOOL && text.boolVal);
        if (password || (textControl && writable)) {
            frame[1] = password ? 3 : 1;
            RECT rect{};
            if (ready(element->get_CurrentBoundingRectangle(&rect)) &&
                rect.right > rect.left && rect.bottom > rect.top &&
                bounds.right > bounds.left && bounds.bottom > bounds.top) {
                double x = (double(rect.left) + rect.right) / 2;
                double y = (double(rect.top) + rect.bottom) / 2;
                if (x >= bounds.left && x < bounds.right && y >= bounds.top && y < bounds.bottom) {
                    auto nx = static_cast<uint16_t>(std::lround((x - bounds.left) * 65535 / (bounds.right - bounds.left)));
                    auto ny = static_cast<uint16_t>(std::lround((y - bounds.top) * 65535 / (bounds.bottom - bounds.top)));
                    frame[1] |= 4;
                    frame[2] = uint8_t(nx); frame[3] = uint8_t(nx >> 8);
                    frame[4] = uint8_t(ny); frame[5] = uint8_t(ny >> 8);
                }
            }
        }
    }();
    CoUninitialize();
    return frame;
}
}

TextFocusFrame readTextFocus(RECT bounds) {
    return readTextFocus(bounds, [] { return false; });
}

TextFocusProbe::TextFocusProbe(std::function<void(const TextFocusFrame&)> completion)
    : completion_(std::move(completion)), worker_([this] { run(); }) {}
TextFocusProbe::~TextFocusProbe() { stop(); }
void TextFocusProbe::stop() {
    { std::lock_guard lock(mutex_); stop_ = true; }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
}
void TextFocusProbe::cancel() {
    std::lock_guard lock(mutex_);
    ++generation_;
    pending_ = false;
    wake_.notify_one();
}
void TextFocusProbe::request(RECT bounds) {
    {
        std::lock_guard lock(mutex_);
        if (stop_) return;
        bounds_ = bounds;
        ++generation_;
        pending_ = true;
        deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(40);
    }
    wake_.notify_one();
}
void TextFocusProbe::run() {
    std::unique_lock lock(mutex_);
    while (!stop_) {
        wake_.wait(lock, [this] { return stop_ || pending_; });
        if (stop_) break;
        const auto ticket = generation_;
        if (wake_.wait_until(lock, deadline_, [this, ticket] { return stop_ || generation_ != ticket; })) continue;
        const RECT bounds = bounds_;
        pending_ = false;
        lock.unlock();
        TextFocusFrame frame{};
        auto cancelled = [this, ticket] {
            std::lock_guard guard(mutex_);
            return stop_ || generation_ != ticket;
        };
        if (!cancelled() && !readTrayTextFocus(bounds, frame) && !cancelled())
            frame = readTextFocus(bounds, cancelled);
        lock.lock();
        if (!stop_ && generation_ == ticket) completion_(frame);
    }
}
}
