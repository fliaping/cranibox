#include "PairTray.h"
#include "HttpClient.h"
#include "SettingsStore.h"
#include "I18n.h"
#include <windows.h>
#include <commctrl.h>
#include <algorithm>

namespace tv {
namespace {
std::wstring label(const std::string& s) {
    auto text = i18n::toWide(s);
    std::erase_if(text, [](wchar_t c) {
        return c < 32 || (c >= 0x7f && c <= 0x9f) || (c >= 0x2028 && c <= 0x202e) ||
               (c >= 0x2066 && c <= 0x2069);
    });
    return text;
}

struct Tray {
    const std::atomic_bool& quitting;
    uint16_t port;
    const std::wstring& keyPath;
    std::string_view language;
    http::Connection conn;
    std::string key, request;
    ULONGLONG nextCheck = 0;

    JsonDoc exchange(const char* decision = "") {
        if (key.empty()) key = settings::readLocalKey(keyPath);
        if (key.empty()) return {};
        std::wstring headers = L"Origin: http://127.0.0.1:" + std::to_wstring(port) + L"\r\n" +
                               settings::kLocalKeyHeaderW + L": " + i18n::toWide(key) + L"\r\n";
        auto doc = MutJsonDoc::object();
        doc.root().set("pid", int(GetCurrentProcessId()));
        if (*decision) doc.root().set("request", request).set("decision", decision);
        auto body = doc.dump();
        http::RequestOptions opts;
        opts.method = L"POST";
        opts.path = L"/api/pair-prompt";
        opts.headers = headers.c_str();
        opts.body = body;
        if (!conn) conn = http::connectDirect(L"127.0.0.1", port, 500, 500, 500, 1000);
        auto response = conn.send(opts);
        if (!response.transportOk) conn = {};
        if (!response.transportOk || response.status != 200) {
            key.clear();
            return {};
        }
        return JsonDoc::parse(response.body);
    }

    static HRESULT CALLBACK callback(HWND window, UINT msg, WPARAM, LPARAM, LONG_PTR data) {
        auto& tray = *reinterpret_cast<Tray*>(data);
        if (msg == TDN_CREATED) {
            SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(window);
        }
        if (msg == TDN_TIMER && (tray.quitting || GetTickCount64() >= tray.nextCheck)) {
            tray.nextCheck = GetTickCount64() + 1000;
            if (tray.quitting || tray.exchange().root().str("request") != tray.request)
                PostMessageW(window, WM_CLOSE, 0, 0);
        }
        return S_OK;
    }

    void show(JsonVal prompt) {
        request = prompt.str("request");
        if (request.empty()) return;
        using i18n::Key;
        const auto lang = i18n::resolveLanguage(language);
        const auto title = i18n::format(i18n::tr(lang, Key::PairTitle), L"{name}", label(prompt.str("name")));
        const auto content = i18n::format(i18n::tr(lang, Key::PairContent), L"{ip}", label(prompt.str("ip")));
        const auto once = i18n::tr(lang, Key::PairOnce);
        const auto trust = i18n::tr(lang, Key::PairTrust);
        const auto deny = i18n::tr(lang, Key::PairDeny);
        TASKDIALOG_BUTTON buttons[] = {
            {102, once.c_str()},
            {101, trust.c_str()},
            {103, deny.c_str()}
        };
        TASKDIALOGCONFIG config{sizeof(config)};
        config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION;
        config.pszWindowTitle = L"TailRemote";
        config.pszMainInstruction = title.c_str();
        config.pszContent = content.c_str();
        config.cButtons = ARRAYSIZE(buttons);
        config.pButtons = buttons;
        config.nDefaultButton = 103;
        config.pfCallback = callback;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(this);
        int choice = 0;
        TaskDialogIndirect(&config, &choice, nullptr, nullptr);
        if (!quitting) exchange(choice == 101 ? "persistent" : choice == 102 ? "once" :
                                choice == 103 ? "deny" : "unavailable");
    }
};
}

void runPairTray(const std::atomic_bool& quitting, uint16_t port, const std::wstring& keyPath, std::string_view language) {
    Tray tray{quitting, port, keyPath, language};
    while (!quitting) {
        if (canPrompt(GetCurrentProcessId())) tray.show(tray.exchange().root());
        else tray.conn = {};
        for (int i = 0; i < 10 && !quitting; ++i) Sleep(100);
    }
}
}
