#include "DirectNetwork.h"
#include "I18n.h"
#include "SettingsStore.h"
#include "SmallContainers.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <bcrypt.h>
#include <array>
#include <cstdio>

namespace tv {
namespace {

inline std::string wideToUtf8(std::wstring_view w) { return i18n::toUtf8(w); }

std::string toLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool parseIPv4(const std::string& ip, std::array<int, 4>& out) {
    int a = 0, b = 0, c = 0, d = 0;
    char extra = 0;
    if (std::sscanf(ip.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &extra) != 4) return false;
    if (a < 0 || a > 255 || b < 0 || b > 255 || c < 0 || c > 255 || d < 0 || d > 255) return false;
    out = {a, b, c, d};
    return true;
}

std::string stripPort(const std::string& authority) {
    if (authority.empty()) return {};
    if (authority.front() == '[') {
        auto end = authority.find(']');
        return end != std::string::npos ? authority.substr(1, end - 1) : authority;
    }
    auto colon = authority.rfind(':');
    return colon != std::string::npos ? authority.substr(0, colon) : authority;
}

std::string classifyInterface(const std::string& ip, const std::string& friendlyName, ULONG ifType) {
    std::array<int, 4> parts{};
    const auto lowerName = toLower(friendlyName);
    const bool looksVpn = ifType == IF_TYPE_TUNNEL ||
                          lowerName.find("tailscale") != std::string::npos ||
                          lowerName.find("wireguard") != std::string::npos ||
                          lowerName.find("zerotier") != std::string::npos ||
                          lowerName.find("vpn") != std::string::npos ||
                          lowerName.starts_with("utun") ||
                          lowerName.starts_with("wg") ||
                          lowerName.starts_with("zt");
    if (parseIPv4(ip, parts)) {
        if (parts[0] == 100 && parts[1] >= 64 && parts[1] <= 127) return "VPN";
        if (looksVpn) return "VPN";
        if (parts[0] == 192 && parts[1] == 168) return "LAN";
        if (parts[0] == 10 || (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31)) {
            if (ifType == IF_TYPE_ETHERNET_CSMACD || ifType == IF_TYPE_IEEE80211) return "LAN";
            return "Private";
        }
    }
    return friendlyName.empty() ? "Network" : friendlyName;
}

} // namespace

bool isExcludedDirectIPv4(std::string_view ip) {
    return ip.starts_with("127.") ||
           ip.starts_with("169.254.") ||
           ip.starts_with("198.18.") ||
           ip.starts_with("198.19.");
}

int directInterfaceRank(const DirectInterface& item, uint32_t ifType, bool isHardware, bool hasGateway) {
    const bool physicalLan = isHardware &&
                             (ifType == IF_TYPE_ETHERNET_CSMACD || ifType == IF_TYPE_IEEE80211);
    if (item.label.starts_with("LAN")) {
        if (physicalLan) return hasGateway ? 0 : 1;
        return hasGateway ? 2 : 3;
    }
    if (item.label.starts_with("VPN")) return 4;
    if (item.label.starts_with("Private")) return 5;
    return 6;
}

bool isValidDirectPort(int port) {
    return port >= 1024 && port <= 65535 && port != 7443 && port != 17581;
}

std::string generateDirectToken(std::string* err) {
    uint8_t bytes[16]{};
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        if (err) *err = "Failed to generate random token";
        return {};
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (uint8_t b : bytes) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0f]);
    }
    return out;
}

bool constantTimeEqual(std::string_view a, std::string_view b) {
    if (a.empty() || a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]);
    return diff == 0;
}

DirectConfig loadDirectConfig() {
    DirectConfig cfg;
    auto doc = settings::read();
    auto sub = doc["directNetwork"];
    if (!sub.isObject()) return cfg;
    cfg.enabled = sub.boolean("enabled", false);
    int port = sub.i32("port", int(DirectConfig::kDefaultPort));
    cfg.port = isValidDirectPort(port) ? static_cast<uint16_t>(port) : DirectConfig::kDefaultPort;
    cfg.token = sub.str("token");
    return cfg;
}

bool saveDirectConfig(const DirectConfig& cfg, std::string* err) {
    return settings::update([&](MutJsonVal root) {
        auto sub = root.addObj("directNetwork");
        sub.set("enabled", cfg.enabled)
           .set("port", cfg.port)
           .set("token", cfg.token);
    }, err);
}

std::vector<DirectInterface> listDirectInterfaces() {
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                  GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG size = 16384;
    std::vector<uint8_t> buf(size);
    ULONG ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                     reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    }
    if (ret != NO_ERROR) return {};

    struct Ranked {
        DirectInterface iface;
        int rank;
    };
    std::vector<Ranked> items;
    std::vector<std::string> seen;

    for (auto* adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) continue;
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        const bool hasGateway = adapter->FirstGatewayAddress != nullptr;
        bool isHardware = false;
        if (adapter->IfType == IF_TYPE_ETHERNET_CSMACD || adapter->IfType == IF_TYPE_IEEE80211) {
            MIB_IF_ROW2 row{};
            row.InterfaceLuid = adapter->Luid;
            if (GetIfEntry2(&row) == NO_ERROR) {
                isHardware = row.InterfaceAndOperStatusFlags.HardwareInterface != 0;
            }
        }

        std::string friendly = adapter->FriendlyName ? wideToUtf8(adapter->FriendlyName) : "";
        for (auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            char ipBuf[INET_ADDRSTRLEN]{};
            if (!InetNtopA(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) continue;
            std::string ip(ipBuf);
            if (isExcludedDirectIPv4(ip) || !insertUnique(seen, ip)) continue;

            std::string kind = classifyInterface(ip, friendly, adapter->IfType);
            DirectInterface entry{friendly.empty() ? ip : friendly, ip, kind + " \xC2\xB7 " + ip};
            int rank = directInterfaceRank(entry, adapter->IfType, isHardware, hasGateway);
            items.push_back({std::move(entry), rank});
        }
    }

    insertionSort(items.begin(), items.end(), [](const Ranked& a, const Ranked& b) {
        if (a.rank != b.rank) return a.rank < b.rank;
        if (a.iface.name != b.iface.name) return a.iface.name < b.iface.name;
        return a.iface.address < b.iface.address;
    });

    std::vector<DirectInterface> out;
    out.reserve(items.size());
    for (auto& item : items) out.push_back(std::move(item.iface));
    return out;
}

std::string resolveDirectHostIP(const std::string& hostHeader, const std::string& clientIP) {
    auto active = listDirectInterfaces();
    if (active.empty()) return {};

    if (!hostHeader.empty()) {
        std::string host = stripPort(hostHeader);
        for (const auto& iface : active) {
            if (iface.address == host) return iface.address;
        }
    }
    std::array<int, 4> clientParts{};
    if (!clientIP.empty() && parseIPv4(clientIP, clientParts)) {
        std::string prefix24 = std::to_string(clientParts[0]) + "." +
                               std::to_string(clientParts[1]) + "." +
                               std::to_string(clientParts[2]) + ".";
        for (const auto& iface : active) {
            if (iface.address.starts_with(prefix24)) return iface.address;
        }
        std::string prefix16 = std::to_string(clientParts[0]) + "." +
                               std::to_string(clientParts[1]) + ".";
        for (const auto& iface : active) {
            if (iface.address.starts_with(prefix16)) return iface.address;
        }
    }
    return active.front().address;
}

std::string directBaseURL(const std::string& ip, uint16_t port) {
    return "http://" + ip + ":" + std::to_string(port);
}

std::string directShareURL(const std::string& ip, uint16_t port, const std::string& token) {
    return "http://" + ip + ":" + std::to_string(port) + "/?token=" + token;
}

void writeDirectStatus(MutJsonVal payload, const DirectConfig& cfg, const std::string& error, bool includeToken) {
    auto ifaces = listDirectInterfaces();
    payload.set("enabled", cfg.enabled).set("port", cfg.port);
    auto addresses = payload.addArr("addresses");
    std::vector<std::string> shareUrls;
    for (const auto& iface : ifaces) {
        auto row = addresses.pushObj();
        row.set("interface", iface.name)
           .set("address", iface.address)
           .set("label", iface.label)
           .set("url", directBaseURL(iface.address, cfg.port));
        if (includeToken && !cfg.token.empty()) {
            auto share = directShareURL(iface.address, cfg.port, cfg.token);
            row.set("shareUrl", share);
            shareUrls.push_back(std::move(share));
        }
    }
    if (!error.empty()) payload.set("error", error);
    if (includeToken && !cfg.token.empty()) {
        payload.set("token", cfg.token);
        auto urls = payload.addArr("urls");
        for (const auto& u : shareUrls) urls.push(u);
    }
}

MutJsonDoc directStatusDoc(const DirectConfig& cfg, const std::string& error, bool includeToken) {
    auto doc = MutJsonDoc::object();
    writeDirectStatus(doc.root(), cfg, error, includeToken);
    return doc;
}

} // namespace tv
