#pragma once
#include "Json.h"
#include "WakeOnLAN.h"
#include <functional>
#include <optional>
#include <string>
#include <vector>
namespace tv {
enum class TailnetErrKind { None, Transient, Fatal };
bool tailscale(std::wstring args, std::string& out, std::string& err, TailnetErrKind* kindOut = nullptr);
struct TailnetPeer {
    std::string id, name, dns, os, curAddr, relay, url, deviceType, lastSeen;
    bool online = true;
    bool active = false;
    bool available = true;
    bool viewing = false;
    std::optional<int> latencyMs;
    std::string networkPath;
    std::vector<std::string> ips;
    std::vector<LanInterface> lan;
    std::string activeNetworkPath() const;
};
struct Tailnet {
    std::string authority, ip, error;
    std::vector<std::string> selfIps;
    std::vector<std::string> certDomains;
    std::vector<TailnetPeer> peers;
};
struct TailnetResult {
    Tailnet net;
    TailnetErrKind errKind = TailnetErrKind::None;
    std::string error;
    bool ok() const { return errKind == TailnetErrKind::None; }
};
TailnetResult readTailnet();
std::vector<TailnetPeer> availableDesktops(
    const std::vector<TailnetPeer>& peers,
    std::function<void(const std::vector<TailnetPeer>&)> onPartial = nullptr);
bool reverseActive(const std::string& dns, bool switchDirection);
std::string deviceName();
std::string deviceType();
bool launchAtLogin();
void ensureDefaultLaunchAtLogin();
std::string resolvedLanguage();
std::string skippedUpdateVersion();
bool saveSettings(JsonVal, std::string* err = nullptr);
bool configureServe(const Tailnet&, std::string& err, TailnetErrKind* kindOut = nullptr);
std::wstring executableDirectory();
} // namespace tv
