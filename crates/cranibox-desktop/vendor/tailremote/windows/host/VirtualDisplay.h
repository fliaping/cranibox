#pragma once
#include "media/VirtualDisplayPolicy.h"
#include <windows.h>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace tv::vdd {

using policy::DriverState;

struct InstallResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::string detail;
};

// Queries the Virtual Display Driver (Root\MttVDD) device state.
DriverState queryDriverState();

// Returns true if the Virtual Display Driver (Root\MttVDD) device is installed (enabled or disabled).
bool isDriverInstalled();

// Returns true if the given GDI display device name (e.g. L"\\\\.\\DISPLAY2") belongs to MttVDD.
bool isVirtualOutput(const std::wstring& deviceName);

// Sends a command to \\.\pipe\MTTVirtualDisplayPipe (returns true if pipe responded).
bool sendPipeCommand(const std::wstring& command, std::string* response = nullptr);

// Writes C:\VirtualDisplayDriver\vdd_settings.xml with the requested monitor count and custom resolution.
bool writeSettingsXml(int monitorCount, int customWidth, int customHeight, std::string& error, int preferredHz = 0);

// Ensures virtual display exists at the requested dimensions (applying hiDPI 2x pixel dimensions when requested).
// Requires driver to be installed first.
bool setVirtualDisplay(int width, int height, bool hiDPI, std::string& error);

// Removes active virtual display (sets count=0 and reloads driver).
bool removeVirtualDisplay(std::string& error);

// Returns true if the current process is elevated (Administrator or LocalSystem).
bool isProcessElevated();

// Offline package supplied by the local tray. The elevated process verifies it again.
InstallResult installBundledDriver(const uint8_t* archive, size_t length, bool checkOnly);

// Silent direct install when the caller is already elevated (machine-wide NSIS setup or Windows Service).
InstallResult installBundledDriverElevated(const uint8_t* archive, size_t length);

int runInstallVdd(const std::vector<std::wstring>& args);

} // namespace tv::vdd
