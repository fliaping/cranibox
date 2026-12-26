#include "VirtualDisplayInternal.h"
#include "VirtualDisplay.h"
#include "media/VirtualDisplayPolicy.h"
#include "WinFs.h"
#include <windows.h>
#include <winhttp.h>
#include <setupapi.h>
#include <devguid.h>
#include <newdev.h>
#include <shellapi.h>
#include <algorithm>
#include <cctype>
#include <cwchar>
#include <memory>

namespace tv::vdd {
using detail::runHiddenProcess;
namespace {

constexpr wchar_t kConfigDir[] = L"C:\\VirtualDisplayDriver";
constexpr wchar_t kConfigFile[] = L"C:\\VirtualDisplayDriver\\vdd_settings.xml";
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\MTTVirtualDisplayPipe";

std::wstring toLowerWide(std::wstring s) {
    for (auto& c : s) c = towlower(c);
    return s;
}

std::wstring findVirtualDisplayDeviceName(bool attachedOnly = true) {
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (attachedOnly && !(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        std::wstring str = toLowerWide(dd.DeviceString);
        std::wstring id = toLowerWide(dd.DeviceID);
        if (str.find(L"virtual display driver") != std::wstring::npos ||
            id.find(L"mttvdd") != std::wstring::npos) {
            return dd.DeviceName;
        }
    }
    return {};
}

bool applyModeToDevice(const std::wstring& deviceName, int targetW, int targetH, DWORD preferredHz = 0);

DWORD currentDisplayFrequency(const std::wstring& deviceName) {
    if (deviceName.empty()) return 0;
    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (!EnumDisplaySettingsExW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &cur, 0))
        return 0;
    return cur.dmDisplayFrequency > 1 ? cur.dmDisplayFrequency : 0;
}

struct SavedMode {
    std::wstring name;
    DEVMODEW mode{};
};

std::vector<SavedMode> snapshotPhysicalModes() {
    std::vector<SavedMode> saved;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        if (isVirtualOutput(dd.DeviceName)) continue;
        DEVMODEW cur{};
        cur.dmSize = sizeof(cur);
        if (EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur, 0)) {
            saved.push_back({dd.DeviceName, cur});
        }
    }
    return saved;
}

void restorePhysicalModes(const std::vector<SavedMode>& saved) {
    for (const auto& phys : saved) {
        DEVMODEW cur{};
        cur.dmSize = sizeof(cur);
        if (!EnumDisplaySettingsExW(phys.name.c_str(), ENUM_CURRENT_SETTINGS, &cur, 0))
            continue;
        if (cur.dmPelsWidth == phys.mode.dmPelsWidth &&
            cur.dmPelsHeight == phys.mode.dmPelsHeight &&
            cur.dmDisplayFrequency == phys.mode.dmDisplayFrequency &&
            cur.dmBitsPerPel == phys.mode.dmBitsPerPel &&
            cur.dmDisplayOrientation == phys.mode.dmDisplayOrientation &&
            cur.dmDisplayFlags == phys.mode.dmDisplayFlags) {
            continue;
        }
        DEVMODEW target = phys.mode;
        target.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY |
                          DM_BITSPERPEL | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS;
        if (ChangeDisplaySettingsExW(phys.name.c_str(), &target, nullptr, CDS_TEST, nullptr) == DISP_CHANGE_SUCCESSFUL) {
            ChangeDisplaySettingsExW(phys.name.c_str(), &target, nullptr, 0, nullptr);
        }
    }
}

bool isVirtualDisplayCloned(const std::wstring& virtDeviceName) {
    DEVMODEW vcur{};
    vcur.dmSize = sizeof(vcur);
    if (!EnumDisplaySettingsExW(virtDeviceName.c_str(), ENUM_CURRENT_SETTINGS, &vcur, 0))
        return false;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        if (_wcsicmp(dd.DeviceName, virtDeviceName.c_str()) == 0) continue;
        DEVMODEW cur{};
        cur.dmSize = sizeof(cur);
        if (EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur, 0)) {
            if (cur.dmPosition.x == vcur.dmPosition.x && cur.dmPosition.y == vcur.dmPosition.y)
                return true;
        }
    }
    return false;
}

bool attachVirtualDisplay(const std::wstring& deviceName, int targetW, int targetH) {
    // Snapshot current non-virtual display positions and modes so attaching the virtual output never resets
    // a user-customized resolution on the physical display.
    auto savedPhysical = snapshotPhysicalModes();
    LONG maxRight = 0;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        DEVMODEW cur{};
        cur.dmSize = sizeof(cur);
        if (EnumDisplaySettingsExW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &cur, 0)) {
            maxRight = std::max(maxRight, cur.dmPosition.x + static_cast<LONG>(cur.dmPelsWidth));
        }
    }

    // 1) Attach ONLY the virtual display via ChangeDisplaySettingsExW so physical displays keep their current mode.
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
    dm.dmPosition.x = maxRight;
    dm.dmPosition.y = 0;
    dm.dmPelsWidth = static_cast<DWORD>(targetW);
    dm.dmPelsHeight = static_cast<DWORD>(targetH);
    dm.dmBitsPerPel = 32;

    LONG r1 = ChangeDisplaySettingsExW(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
    LONG r2 = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    if (r1 == DISP_CHANGE_SUCCESSFUL && r2 == DISP_CHANGE_SUCCESSFUL) {
        for (int i = 0; i < 15; ++i) {
            if (!findVirtualDisplayDeviceName(true).empty()) return true;
            Sleep(200);
        }
    }

    // 2) Fallback: ask Windows CCD to extend, then immediately restore any physical display resolution that CCD reset.
    if (SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY) == ERROR_SUCCESS) {
        for (int i = 0; i < 15; ++i) {
            if (!findVirtualDisplayDeviceName(true).empty()) {
                restorePhysicalModes(savedPhysical);
                return true;
            }
            Sleep(200);
        }
    }
    return !findVirtualDisplayDeviceName(true).empty();
}

// Polls until the virtual display is attached in extended topology and accepts targetW x targetH.
// Handles asynchronous RELOAD_DRIVER teardown/restart, transient DWM/CCD mode-list lag,
// detached monitors, and first-connect Clone/Duplicate topology.
bool waitAndApplyVirtualDisplayMode(int pxW, int pxH, DWORD maxWaitMs, bool afterReload, bool waitForTeardown, bool& sawDevice, DWORD preferredHz = 0) {
    sawDevice = false;
    if (afterReload && waitForTeardown) {
        // Wait briefly for MttVDD's async RELOAD_DRIVER to detach/tear down the pre-reload output
        // so we don't match stale pre-reload state before WUDFHost restarts.
        const ULONGLONG tdStart = GetTickCount64();
        while (GetTickCount64() - tdStart < 2000ULL) {
            if (findVirtualDisplayDeviceName(true).empty()) break;
            Sleep(100);
        }
    } else if (afterReload) {
        Sleep(300);
    }
    const ULONGLONG start = GetTickCount64();
    ULONGLONG lastAttachAttempt = 0;
    ULONGLONG lastExtendAttempt = 0;

    while (true) {
        const ULONGLONG elapsed = GetTickCount64() - start;
        std::wstring devName = findVirtualDisplayDeviceName(true);
        if (!devName.empty()) {
            sawDevice = true;
            if (isVirtualDisplayCloned(devName)) {
                if (lastExtendAttempt == 0 || elapsed - lastExtendAttempt >= 1500) {
                    lastExtendAttempt = elapsed;
                    SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
                }
            } else if (applyModeToDevice(devName, pxW, pxH, preferredHz)) {
                // Verify the output stays attached at the requested mode after a brief settle tick.
                Sleep(200);
                std::wstring verifyDev = findVirtualDisplayDeviceName(true);
                DEVMODEW cur{};
                cur.dmSize = sizeof(cur);
                if (!verifyDev.empty() &&
                    EnumDisplaySettingsExW(verifyDev.c_str(), ENUM_CURRENT_SETTINGS, &cur, 0) &&
                    int(cur.dmPelsWidth) == pxW && int(cur.dmPelsHeight) == pxH) {
                    return true;
                }
            }
        } else {
            std::wstring detached = findVirtualDisplayDeviceName(false);
            if (!detached.empty()) {
                sawDevice = true;
                const ULONGLONG attachDelay = afterReload ? 1500ULL : 0ULL;
                if (elapsed >= attachDelay && (lastAttachAttempt == 0 || elapsed - lastAttachAttempt >= 2000)) {
                    lastAttachAttempt = elapsed;
                    attachVirtualDisplay(detached, pxW, pxH);
                    devName = findVirtualDisplayDeviceName(true);
                    if (!devName.empty() && !isVirtualDisplayCloned(devName) && applyModeToDevice(devName, pxW, pxH, preferredHz)) {
                        return true;
                    }
                }
            }
        }
        if (elapsed >= maxWaitMs) break;
        Sleep(250);
    }
    return false;
}

bool applyModeToDevice(const std::wstring& deviceName, int targetW, int targetH, DWORD preferredHz) {
    DEVMODEW cur{};
    cur.dmSize = sizeof(cur);
    if (!EnumDisplaySettingsExW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &cur, 0))
        return false;
    if (policy::isCurrentModeSatisfactory(cur.dmPelsWidth, cur.dmPelsHeight, cur.dmDisplayFrequency,
                                          static_cast<uint32_t>(targetW), static_cast<uint32_t>(targetH),
                                          preferredHz)) {
        return true;
    }

    DEVMODEW best{};
    DEVMODEW m{};
    m.dmSize = sizeof(m);
    for (DWORD i = 0; EnumDisplaySettingsExW(deviceName.c_str(), i, &m, 0); ++i) {
        if (int(m.dmPelsWidth) == targetW && int(m.dmPelsHeight) == targetH && m.dmBitsPerPel == 32) {
            if (policy::isBetterRefreshRate(m.dmDisplayFrequency, best.dmDisplayFrequency,
                                            best.dmSize != 0, preferredHz)) {
                best = m;
            }
        }
    }
    if (!best.dmSize) return false;
    if (cur.dmPelsWidth == best.dmPelsWidth &&
        cur.dmPelsHeight == best.dmPelsHeight &&
        cur.dmDisplayFrequency == best.dmDisplayFrequency &&
        cur.dmBitsPerPel == best.dmBitsPerPel) {
        return true;
    }
    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
    return ChangeDisplaySettingsExW(deviceName.c_str(), &best, nullptr, CDS_TEST, nullptr) == DISP_CHANGE_SUCCESSFUL &&
           ChangeDisplaySettingsExW(deviceName.c_str(), &best, nullptr, 0, nullptr) == DISP_CHANGE_SUCCESSFUL;
}

bool installRootMttVddDevice(const std::wstring& infPath) {
    if (isDriverInstalled()) return true;

    GUID classGuid = GUID_DEVCLASS_DISPLAY;
    HDEVINFO devInfo = SetupDiCreateDeviceInfoList(&classGuid, nullptr);
    if (devInfo == INVALID_HANDLE_VALUE) return false;

    SP_DEVINFO_DATA devData{};
    devData.cbSize = sizeof(devData);
    bool created = SetupDiCreateDeviceInfoW(devInfo, L"MttVDD", &classGuid, L"Virtual Display Driver",
                                            nullptr, DICD_GENERATE_ID, &devData) != FALSE;
    if (!created) {
        SetupDiDestroyDeviceInfoList(devInfo);
        return false;
    }

    const wchar_t hwId[] = L"Root\\MttVDD\0";
    bool ok = SetupDiSetDeviceRegistryPropertyW(devInfo, &devData, SPDRP_HARDWAREID,
                                                reinterpret_cast<const BYTE*>(hwId), sizeof(hwId)) != FALSE &&
              SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devInfo, &devData) != FALSE;
    if (!ok) {
        SetupDiDestroyDeviceInfoList(devInfo);
        return false;
    }

    BOOL rebootRequired = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, L"Root\\MttVDD", infPath.c_str(),
                                            INSTALLFLAG_FORCE, &rebootRequired)) {
        SetupDiCallClassInstaller(DIF_REMOVE, devInfo, &devData);
        SetupDiDestroyDeviceInfoList(devInfo);
        return false;
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return isDriverInstalled();
}

} // namespace

bool isDriverInstalled() {
    HDEVINFO devInfo = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
    if (devInfo == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &data); ++i) {
        wchar_t buf[512]{};
        if (SetupDiGetDeviceRegistryPropertyW(devInfo, &data, SPDRP_HARDWAREID, nullptr,
                                              reinterpret_cast<PBYTE>(buf), sizeof(buf), nullptr)) {
            for (const wchar_t* p = buf; *p; p += wcslen(p) + 1) {
                auto lower = toLowerWide(p);
                if (lower == L"root\\mttvdd" || lower == L"mttvdd" || lower.find(L"mttvdd") != std::wstring::npos) {
                    found = true;
                    break;
                }
            }
        }
        if (found) break;
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    return found;
}

bool isVirtualOutput(const std::wstring& deviceName) {
    if (deviceName.empty()) return false;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (_wcsicmp(dd.DeviceName, deviceName.c_str()) == 0) {
            std::wstring str = toLowerWide(dd.DeviceString);
            std::wstring id = toLowerWide(dd.DeviceID);
            return str.find(L"virtual display driver") != std::wstring::npos ||
                   id.find(L"mttvdd") != std::wstring::npos;
        }
    }
    return false;
}

bool sendPipeCommand(const std::wstring& command, std::string* response) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (!WaitNamedPipeW(kPipeName, 1500)) {
            Sleep(200);
            continue;
        }
        HANDLE pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(200);
            continue;
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);

        // MttVDD pipe expects wide string (UTF-16LE) commands
        DWORD written = 0;
        const DWORD bytesToWrite = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
        bool ok = WriteFile(pipe, command.c_str(), bytesToWrite, &written, nullptr) != FALSE;
        if (ok && response) {
            char buf[2048]{};
            DWORD read = 0;
            if (ReadFile(pipe, buf, sizeof(buf) - 1, &read, nullptr) && read > 0) {
                response->assign(buf, read);
            }
        }
        CloseHandle(pipe);
        if (ok) return true;
    }
    return false;
}

bool writeSettingsXml(int monitorCount, int customWidth, int customHeight, std::string& error, int preferredHz) {
    fs::createDirectories(kConfigDir);

    std::string xml;
    xml.reserve(1536);
    xml += "<?xml version='1.0' encoding='utf-8'?>\n"
           "<vdd_settings>\n"
           "  <monitors>\n"
           "    <count>" + std::to_string(std::clamp(monitorCount, 0, 4)) + "</count>\n"
           "  </monitors>\n"
           "  <gpu>\n"
           "    <friendlyname>default</friendlyname>\n"
           "  </gpu>\n"
           "  <global>\n"
           "    <g_refresh_rate>60</g_refresh_rate>\n"
           "    <g_refresh_rate>90</g_refresh_rate>\n"
           "    <g_refresh_rate>120</g_refresh_rate>\n"
           "  </global>\n"
           "  <resolutions>\n";
    if (customWidth >= 640 && customHeight >= 480) {
        const uint32_t customHz = policy::sanitizeXmlRefreshRate(preferredHz > 0 ? static_cast<uint32_t>(preferredHz) : 0u);
        xml += "    <resolution><width>" + std::to_string(customWidth) + "</width><height>" +
               std::to_string(customHeight) + "</height><refresh_rate>" + std::to_string(customHz) +
               "</refresh_rate></resolution>\n";
    }
    xml += "    <resolution><width>1280</width><height>720</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>1600</width><height>900</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>1920</width><height>1080</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>1920</width><height>1200</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>2560</width><height>1440</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>2560</width><height>1600</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>3000</width><height>2000</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>3440</width><height>1440</height><refresh_rate>60</refresh_rate></resolution>\n"
           "    <resolution><width>3840</width><height>2160</height><refresh_rate>60</refresh_rate></resolution>\n"
           "  </resolutions>\n"
           "  <logging>\n"
           "    <SendLogsThroughPipe>true</SendLogsThroughPipe>\n"
           "    <logging>false</logging>\n"
           "    <debuglogging>false</debuglogging>\n"
           "  </logging>\n"
           "  <colour>\n"
           "    <SDR10bit>false</SDR10bit>\n"
           "    <HDRPlus>false</HDRPlus>\n"
           "    <ColourFormat>RGB</ColourFormat>\n"
           "  </colour>\n"
           "  <cursor>\n"
           "    <HardwareCursor>true</HardwareCursor>\n"
           "    <CursorMaxX>128</CursorMaxX>\n"
           "    <CursorMaxY>128</CursorMaxY>\n"
           "    <AlphaCursorSupport>true</AlphaCursorSupport>\n"
           "  </cursor>\n"
           "  <iddcx>\n"
           "    <D3D12SwapChain>true</D3D12SwapChain>\n"
           "    <VirtualI2c>false</VirtualI2c>\n"
           "    <StaticDesktopReencodeFrameCount>0</StaticDesktopReencodeFrameCount>\n"
           "  </iddcx>\n"
           "</vdd_settings>\n";

    const std::wstring target(kConfigFile);
    const std::wstring tmp = target + L".tmp";
    {
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            error = "Cannot write C:\\VirtualDisplayDriver\\vdd_settings.xml (permission denied)";
            return false;
        }
        size_t done = 0;
        bool ok = true;
        while (done < xml.size()) {
            DWORD written = 0;
            DWORD want = static_cast<DWORD>(std::min<size_t>(xml.size() - done, 1024u * 1024u));
            if (!WriteFile(f, xml.data() + done, want, &written, nullptr) || written == 0) {
                ok = false;
                break;
            }
            done += written;
        }
        CloseHandle(f);
        if (!ok) {
            fs::removePath(tmp);
            error = "Failed to flush vdd_settings.xml";
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::removePath(tmp);
        error = "Could not replace vdd_settings.xml";
        return false;
    }
    return true;
}

bool setVirtualDisplay(int width, int height, bool hiDPI, std::string& error) {
    if (!isDriverInstalled()) {
        error = "Virtual Display Driver is not installed.";
        return false;
    }
    int pxW = std::clamp(width * (hiDPI ? 2 : 1), 640, 5120);
    int pxH = std::clamp(height * (hiDPI ? 2 : 1), 480, 2880);
    // Keep even dimensions for hardware video encoders
    pxW &= ~1;
    pxH &= ~1;

    const auto savedPhysical = snapshotPhysicalModes();

    // 1) If already attached and supports the requested mode, switch directly.
    std::wstring devName = findVirtualDisplayDeviceName(true);
    const DWORD preferredHz = currentDisplayFrequency(devName);
    if (!devName.empty()) {
        if (isVirtualDisplayCloned(devName)) {
            SetDisplayConfig(0, nullptr, 0, nullptr, SDC_TOPOLOGY_EXTEND | SDC_APPLY);
            Sleep(250);
            devName = findVirtualDisplayDeviceName(true);
        }
        if (!devName.empty() && !isVirtualDisplayCloned(devName) && applyModeToDevice(devName, pxW, pxH, preferredHz)) {
            restorePhysicalModes(savedPhysical);
            return true;
        }
    }
    // 2) If detached (from a previous removeVirtualDisplay), re-attach via CCD Extend and switch mode.
    if (devName.empty()) {
        std::wstring detached = findVirtualDisplayDeviceName(false);
        if (!detached.empty() && attachVirtualDisplay(detached, pxW, pxH)) {
            devName = findVirtualDisplayDeviceName(true);
            if (!devName.empty() && !isVirtualDisplayCloned(devName) && applyModeToDevice(devName, pxW, pxH, preferredHz)) {
                restorePhysicalModes(savedPhysical);
                return true;
            }
        }
    }

    // Fallback: custom resolution not yet in driver mode list, or driver has no monitor yet -> update XML & reload.
    if (!writeSettingsXml(1, pxW, pxH, error, static_cast<int>(preferredHz)))
        return false;

    const bool hadAttachedBeforeReload = !findVirtualDisplayDeviceName(true).empty();
    const bool reloaded = sendPipeCommand(L"RELOAD_DRIVER");

    bool sawDevice = false;
    if (!waitAndApplyVirtualDisplayMode(pxW, pxH, 10000, reloaded, hadAttachedBeforeReload && reloaded, sawDevice, preferredHz)) {
        restorePhysicalModes(savedPhysical);
        error = sawDevice
            ? "Failed to apply display mode after reloading virtual display driver."
            : "Virtual display did not appear after reloading driver.";
        return false;
    }
    restorePhysicalModes(savedPhysical);
    return true;
}

bool detachViaDisplayConfig(const std::vector<std::wstring>& virtualDevices) {
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0)
        return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
        return false;
    paths.resize(pathCount);
    modes.resize(modeCount);

    bool modified = false;
    for (auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME srcName{};
        srcName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        srcName.header.size = sizeof(srcName);
        srcName.header.adapterId = path.sourceInfo.adapterId;
        srcName.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&srcName.header) != ERROR_SUCCESS) continue;
        for (const auto& dev : virtualDevices) {
            if (_wcsicmp(srcName.viewGdiDeviceName, dev.c_str()) == 0) {
                path.flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
                modified = true;
                break;
            }
        }
    }
    if (!modified) return false;
    return SetDisplayConfig(static_cast<UINT32>(paths.size()), paths.data(),
                            static_cast<UINT32>(modes.size()), modes.data(),
                            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE) == ERROR_SUCCESS;
}

bool removeVirtualDisplay(std::string& error) {
    if (!isDriverInstalled()) return true;

    std::vector<std::wstring> virtualDevices;
    int totalAttached = 0;
    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
        if (!(dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)) continue;
        ++totalAttached;
        std::wstring str = toLowerWide(dd.DeviceString);
        std::wstring id = toLowerWide(dd.DeviceID);
        if (str.find(L"virtual display driver") != std::wstring::npos ||
            id.find(L"mttvdd") != std::wstring::npos) {
            virtualDevices.emplace_back(dd.DeviceName);
        }
    }

    if (virtualDevices.empty()) return true;
    if (totalAttached <= static_cast<int>(virtualDevices.size())) {
        error = "Cannot remove the only active display.";
        return false;
    }

    // MttVDD rejects <count>0</count> and falls back to 1 monitor; detach via Windows CCD (SetDisplayConfig) first,
    // falling back to ChangeDisplaySettingsExW — both work without UAC.
    if (!detachViaDisplayConfig(virtualDevices)) {
        for (const auto& devName : virtualDevices) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            dm.dmPosition.x = 0;
            dm.dmPosition.y = 0;
            dm.dmPelsWidth = 0;
            dm.dmPelsHeight = 0;
            ChangeDisplaySettingsExW(devName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
        }
        ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    }

    for (int i = 0; i < 20; ++i) {
        if (findVirtualDisplayDeviceName(true).empty()) return true;
        Sleep(200);
    }
    error = "Virtual display could not be detached from desktop.";
    return false;
}

bool isProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    bool elevated = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &sz) && elev.TokenIsElevated != 0;
    CloseHandle(token);
    return elevated;
}

int runInstallVdd(const std::vector<std::wstring>& args) {
    // args: ["--install-vdd", driverDir, initialCount, width, height]
    if (args.size() < 2) return 2;
    std::wstring driverDir = args[1];
    int initialCount = (args.size() >= 3 && args[2] == L"1") ? 1 : 0;
    int width = 1920, height = 1080;
    if (args.size() >= 5) {
        wchar_t* endW = nullptr;
        wchar_t* endH = nullptr;
        long w = std::wcstol(args[3].c_str(), &endW, 10);
        long h = std::wcstol(args[4].c_str(), &endH, 10);
        if (endW && endW != args[3].c_str() && endH && endH != args[4].c_str()) {
            width = std::clamp(static_cast<int>(w), 640, 5120);
            height = std::clamp(static_cast<int>(h), 480, 2880);
        }
    }

    auto infPath = fs::join(driverDir, L"MttVDD.inf");
    if (!fs::exists(infPath)) return 3;

    // 1. Create C:\VirtualDisplayDriver and grant Users modify permission so future
    //    add/remove/resize operations work without UAC.
    fs::createDirectories(kConfigDir);
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    auto icacls = fs::join(sysDir, L"icacls.exe");
    runHiddenProcess(icacls,
                     L"\"" + icacls + L"\" \"" + std::wstring(kConfigDir) + L"\" /grant *S-1-5-32-545:(OI)(CI)M /Q",
                     15000);

    // 2. Write initial vdd_settings.xml before starting the device so it boots with the exact desired count/mode
    std::string xmlErr;
    if (!writeSettingsXml(initialCount, width, height, xmlErr)) return 4;

    // 3. Stage driver into Windows Driver Store via pnputil
    auto pnputil = fs::join(sysDir, L"pnputil.exe");
    DWORD pnpCode = 0;
    runHiddenProcess(pnputil,
                     L"\"" + pnputil + L"\" /add-driver \"" + infPath + L"\" /install",
                     45000, &pnpCode);

    // 4. Register and bind Root\MttVDD device node if not already present
    const auto savedPhysical = snapshotPhysicalModes();
    const bool wasInstalled = isDriverInstalled();
    if (!installRootMttVddDevice(infPath)) return 5;

    // 5. If initialCount > 0, wait for the virtual display to attach and apply the requested mode.
    if (initialCount > 0) {
        const bool hadAttached = !findVirtualDisplayDeviceName(true).empty();
        bool reloaded = wasInstalled && sendPipeCommand(L"RELOAD_DRIVER");
        bool sawDevice = false;
        bool ok = waitAndApplyVirtualDisplayMode(width, height, 10000, reloaded, hadAttached && reloaded, sawDevice);
        if (!ok && !wasInstalled) {
            const bool hadAttachedNow = !findVirtualDisplayDeviceName(true).empty();
            if (sendPipeCommand(L"RELOAD_DRIVER")) {
                ok = waitAndApplyVirtualDisplayMode(width, height, 8000, true, hadAttachedNow, sawDevice);
            }
        }
        restorePhysicalModes(savedPhysical);
        if (!ok) return 6;
    }
    return 0;
}

} // namespace tv::vdd
