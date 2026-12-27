// Adapter for the upstream service role. No standalone HTTP listener, tray,
// shell, local management API or file transfer is started in the console child.
#include <winsock2.h>
#include "HostInternal.h"
#include "Service.h"
#include "ProtectedFs.h"
#include "WinFs.h"
#include "media/TimerResolution.h"
#include <roapi.h>
#include <wtsapi32.h>
#include <memory>

namespace {
using namespace tv;
struct Console {
    http::Server routes;
    host_detail::HostState state;
    HANDLE stop;
    explicit Console(HANDLE event) : state({}, false), stop(event) {
        state.consoleHost = true;
        state.net.ip = "127.0.0.1";
        state.local = [](const auto&) { return false; };
        state.available = [] { return displays(); };
        host_detail::registerCommonRoutes(routes, false, state);
    }
    ~Console() { CloseHandle(stop); }
};
std::unique_ptr<Console> console;
bool trustedImage() {
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(nullptr, path, 32768);
    return n && n < 32768 && fs::isTrustedServiceExecutable(path);
}
}

extern "C" int cb_console_service() {
    if (!trustedImage()) return ERROR_ACCESS_DENIED;
    return tv::runService();
}

extern "C" int cb_console_start() {
    if (!trustedImage() || console) return 0;
    DWORD id = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &id) || !id || id != WTSGetActiveConsoleSessionId()) return 0;
    HANDLE event = OpenEventW(SYNCHRONIZE, FALSE, L"Global\\CraniBoxConsole.ServiceStop");
    if (!event) return 0;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    tv::allowHighTimerResolution();
    if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) { CloseHandle(event); return 0; }
    console = std::make_unique<Console>(event);
    return console->routes.wsaOk();
}

// Called on the initializing thread. The process exits after shutdown. Keep the
// owner alive until all dispatched Rust and media workers have stopped.
extern "C" int cb_console_poll() {
    if (!console || WaitForSingleObject(console->stop, 0) != WAIT_TIMEOUT) return 0;
    std::vector<std::shared_ptr<tv::Session>> expired;
    auto& state = console->state;
    bool streaming = false;
    {
        std::lock_guard lock(state.mutex);
        for (auto it = state.sessions.begin(); it != state.sessions.end();) {
            if (it->second.session->expired()) {
                expired.push_back(std::move(it->second.session));
                it = state.sessions.erase(it);
            } else ++it;
        }
        streaming = !state.sessions.empty();
    }
    SetThreadExecutionState(streaming ? ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);
    return 1;
}

extern "C" int cb_console_api(const char* method, const char* path, const char* data,
                                size_t size, char* out, size_t cap, size_t* written) {
    if (!console || size > 524288 || WaitForSingleObject(console->stop, 0) != WAIT_TIMEOUT) return 503;
    tv::http::Request req;
    req.method = method;
    req.path = path;
    req.headers["x-forwarded-for"] = "127.0.0.1"; // one pinned controller per installation
    if (size) req.body.assign(data, size);
    req.contentLength = size;
    tv::http::Response res;
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    const bool found = console->routes.dispatchConsole(req, res);
    if (SUCCEEDED(hr)) RoUninitialize();
    if (!found) return 404;
    if (res.provider || res.body.size() > cap) return 500;
    *written = res.body.size();
    if (*written) memcpy(out, res.body.data(), *written);
    return res.status;
}
