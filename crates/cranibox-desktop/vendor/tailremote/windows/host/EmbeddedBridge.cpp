#include <winsock2.h>
#include "Host.h"
#include "Service.h"
#include "VirtualDisplay.h"
#include "tailrtc.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace {
struct EmbeddedHandle {
    std::atomic_bool quitting{false};
    std::atomic<uint16_t> port{0};
    std::mutex mu;
    std::condition_variable cv;
    bool ready = false;
    bool failed = false;
    std::string error;
    std::thread worker;
};

void writeErr(const std::string& msg, char* buf, size_t cap) {
    if (!buf || cap == 0) return;
    std::snprintf(buf, cap, "%s", msg.c_str());
}

std::wstring utf8ToWide(const char* s) {
    if (!s || !*s) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (len <= 1) return {};
    std::wstring out(static_cast<size_t>(len - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out.data(), len);
    return out;
}
} // namespace

extern "C" {

// Only the local tray invokes setup. The viewer must never trigger UAC.
int tr_embedded_setup_display_driver(const uint8_t* archive, size_t length, int checkOnly, char* error, size_t cap) {
    using namespace tv::vdd;
    if (!checkOnly && isDriverInstalled()) return queryDriverState() == DriverState::Disabled ? 2 : 0;
    auto result = installBundledDriver(archive, length, checkOnly != 0);
    if (!result.ok) writeErr(result.error + (result.detail.empty() ? "" : "\n" + result.detail), error, cap);
    return result.ok ? 0 : result.cancelled ? 1 : 3;
}

int tr_embedded_install_bundled_vdd_elevated(const uint8_t* archive, size_t length, char* error, size_t cap) {
    using namespace tv::vdd;
    auto result = installBundledDriverElevated(archive, length);
    if (!result.ok) writeErr(result.error + (result.detail.empty() ? "" : "\n" + result.detail), error, cap);
    return result.ok ? 0 : 3;
}

int tr_embedded_vdd_state() {
    using namespace tv::vdd;
    switch (queryDriverState()) {
    case DriverState::Installed: return 1;
    case DriverState::Disabled: return 2;
    case DriverState::NotInstalled:
    default: return 0;
    }
}

int tr_embedded_ensure_sas_policy() {
    return tv::ensureSoftwareSasPolicy() ? 1 : 0;
}

void tr_embedded_invoke_send_sas() {
    tv::invokeSendSas();
}

int tr_embedded_install_display_driver(const wchar_t* package) {
    if (!package || !*package) return 2;
    // The elevated helper re-verifies the pinned archive and its signed payload.
    return tv::vdd::runInstallVdd({L"--install-vdd", package, L"0", L"1920", L"1080"});
}

static void* start_embedded_impl(uint16_t port, const char* web_dir, bool console_service, const char* internal_key, char* err_buf, size_t err_cap) {
    if (!web_dir || !*web_dir) {
        writeErr("web_dir is required", err_buf, err_cap);
        return nullptr;
    }
    if (console_service) {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
    auto* h = new EmbeddedHandle();
    std::wstring webWide = utf8ToWide(web_dir);
    std::string keyCopy = (internal_key && *internal_key) ? std::string(internal_key) : std::string{};

    h->worker = std::thread([h, port, webWide = std::move(webWide), console_service, keyCopy = std::move(keyCopy)]() {
        tv::HostTestOptions opts;
        opts.embedded = true;
        opts.consoleService = console_service;
        opts.port = static_cast<int>(port);
        opts.internalKey = keyCopy;
        opts.webDirOverride = webWide;
        opts.listening = [h](int bound) {
            h->port.store(static_cast<uint16_t>(bound), std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(h->mu);
                h->ready = true;
            }
            h->cv.notify_all();
        };
        std::string err;
        bool ok = tv::serve(true, h->quitting, nullptr, nullptr, &opts, &err);
        if (!ok) {
            std::lock_guard<std::mutex> lk(h->mu);
            if (!h->ready) {
                h->failed = true;
                h->error = err.empty() ? "TailRemote Windows host failed to start" : err;
                h->ready = true;
            }
            h->cv.notify_all();
        }
    });

    {
        std::unique_lock<std::mutex> lk(h->mu);
        bool signaled = h->cv.wait_for(lk, std::chrono::seconds(10), [h] { return h->ready; });
        if (!signaled) {
            h->quitting.store(true, std::memory_order_release);
            lk.unlock();
            if (h->worker.joinable()) h->worker.join();
            delete h;
            writeErr("TailRemote Windows host timed out while starting", err_buf, err_cap);
            return nullptr;
        }
        if (h->failed) {
            std::string err = h->error;
            lk.unlock();
            if (h->worker.joinable()) h->worker.join();
            delete h;
            writeErr(err, err_buf, err_cap);
            return nullptr;
        }
    }
    return h;
}

void* tr_embedded_start(uint16_t port, const char* web_dir, char* err_buf, size_t err_cap) {
    return start_embedded_impl(port, web_dir, false, nullptr, err_buf, err_cap);
}

void* tr_embedded_start_console(uint16_t port, const char* web_dir, const char* internal_key, char* err_buf, size_t err_cap) {
    return start_embedded_impl(port, web_dir, true, internal_key, err_buf, err_cap);
}

uint16_t tr_embedded_http_port(const void* handle) {
    if (!handle) return 0;
    return static_cast<const EmbeddedHandle*>(handle)->port.load(std::memory_order_acquire);
}

int tr_embedded_has_udp_port(const void* handle, uint16_t udp_port) {
    if (!handle) return 0;
    return tailrtc_is_active_local_port(udp_port);
}

void tr_embedded_stop(void* handle) {
    if (!handle) return;
    auto* h = static_cast<EmbeddedHandle*>(handle);
    h->quitting.store(true, std::memory_order_release);
    if (h->worker.joinable()) {
        h->worker.join();
    }
    delete h;
}

} // extern "C"
