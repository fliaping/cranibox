#include "Firewall.h"
#include "DirectNetwork.h"
#include "WinFs.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <netfw.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace tv {
namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kLegacyRuleName[] = L"TailRemote";
constexpr wchar_t kUdpRuleName[] = L"TailRemote (UDP)";
constexpr wchar_t kTcpRuleName[] = L"TailRemote (TCP)";
constexpr long kAllProfiles =
    NET_FW_PROFILE2_DOMAIN | NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC;

struct ComScope {
    bool uninit = false;
    bool ok = false;
    ComScope() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            uninit = true;
            ok = true;
        } else if (hr == RPC_E_CHANGED_MODE) {
            ok = true;
        }
    }
    ~ComScope() {
        if (uninit) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

struct Bstr {
    BSTR ptr = nullptr;
    Bstr() = default;
    explicit Bstr(const wchar_t* s) : ptr(s ? SysAllocString(s) : nullptr) {}
    explicit Bstr(const std::wstring& s)
        : ptr(SysAllocStringLen(s.c_str(), static_cast<UINT>(s.size()))) {}
    ~Bstr() {
        if (ptr) SysFreeString(ptr);
    }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;
    BSTR* put() {
        if (ptr) {
            SysFreeString(ptr);
            ptr = nullptr;
        }
        return &ptr;
    }
    operator BSTR() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

bool isProcessElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD size = sizeof(elev);
    bool ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &size) &&
              elev.TokenIsElevated != 0;
    CloseHandle(token);
    return ok;
}

std::wstring currentExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

std::wstring expandPath(const wchar_t* raw) {
    if (!raw || !*raw) return {};
    std::wstring s(raw);
    if (s.find(L'%') != std::wstring::npos) {
        DWORD need = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
        if (need > 0 && need <= 32768) {
            std::wstring expanded(need, L'\0');
            DWORD written = ExpandEnvironmentStringsW(s.c_str(), expanded.data(), need);
            if (written > 0 && written <= need) {
                expanded.resize(written - 1);
                s = std::move(expanded);
            }
        }
    }
    return fs::normalize(s);
}

bool pathsEqual(const wchar_t* rulePath, const std::wstring& targetPath) {
    std::wstring expanded = expandPath(rulePath);
    if (expanded.empty() || targetPath.empty()) return false;
    return _wcsicmp(expanded.c_str(), targetPath.c_str()) == 0;
}

ComPtr<INetFwRules> openFirewallRules() {
    ComPtr<INetFwPolicy2> policy;
    if (FAILED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&policy))) || !policy) {
        return {};
    }
    ComPtr<INetFwRules> rules;
    if (FAILED(policy->get_Rules(&rules)) || !rules) return {};
    return rules;
}

void removeRulesByName(INetFwRules* rules, const wchar_t* name) {
    Bstr bName(name);
    if (!bName) return;
    for (int i = 0; i < 16; ++i) {
        ComPtr<INetFwRule> existing;
        if (FAILED(rules->Item(bName, &existing)) || !existing) break;
        existing.Reset();
        if (FAILED(rules->Remove(bName))) break;
    }
}

bool isAsciiSpace(wchar_t ch) {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n' || ch == L'\v' || ch == L'\f';
}

std::wstring_view trimAsciiSpace(std::wstring_view s) {
    while (!s.empty() && isAsciiSpace(s.front())) s.remove_prefix(1);
    while (!s.empty() && isAsciiSpace(s.back())) s.remove_suffix(1);
    return s;
}

bool appendUniqueToken(std::vector<std::wstring>& tokens, std::wstring_view token) {
    std::wstring value(token);
    for (const auto& existing : tokens) {
        if (_wcsicmp(existing.c_str(), value.c_str()) == 0) return false;
    }
    tokens.push_back(std::move(value));
    return true;
}

std::wstring joinTokens(const std::vector<std::wstring>& tokens) {
    std::wstring out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) out.push_back(L',');
        out.append(tokens[i]);
    }
    return out;
}

bool isFirewallAddressKeyword(std::wstring_view token) {
    if (token.empty()) return false;
    if (token.size() > 1 && (token.back() == L'4' || token.back() == L'6')) {
        token.remove_suffix(1);
    }
    static constexpr const wchar_t* kKeywords[] = {
        L"LocalSubnet",          L"DNS",         L"DHCP",        L"WINS",
        L"DefaultGateway",       L"Internet",    L"Intranet",    L"RmtIntranet",
        L"IntranetRemoteAccess", L"PlayToDevice", L"CaptivePortal",
    };
    const std::wstring value(token);
    for (const wchar_t* keyword : kKeywords) {
        if (_wcsicmp(value.c_str(), keyword) == 0) return true;
    }
    return false;
}

bool parseIpv4(std::wstring_view s, uint32_t& outHostOrder) {
    if (s.empty() || s.size() >= 64) return false;
    wchar_t buf[64]{};
    std::wmemcpy(buf, s.data(), s.size());
    IN_ADDR addr{};
    if (InetPtonW(AF_INET, buf, &addr) != 1) return false;
    outHostOrder = ntohl(addr.S_un.S_addr);
    return true;
}

bool parseIpv6(std::wstring_view s, uint8_t outBytes[16]) {
    if (s.empty() || s.size() >= 64 || s.find(L'%') != std::wstring_view::npos) return false;
    wchar_t buf[64]{};
    std::wmemcpy(buf, s.data(), s.size());
    IN6_ADDR addr{};
    if (InetPtonW(AF_INET6, buf, &addr) != 1) return false;
    std::memcpy(outBytes, addr.u.Byte, 16);
    return true;
}

bool parsePrefixLength(std::wstring_view s, uint32_t maxLen) {
    if (s.empty() || s.size() > 3) return false;
    uint32_t val = 0;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') return false;
        val = val * 10 + static_cast<uint32_t>(ch - L'0');
    }
    return val <= maxLen;
}

bool isValidIpv4Mask(uint32_t mask) {
    const uint32_t inv = ~mask;
    return (inv & (inv + 1u)) == 0;
}

bool isValidRemoteAddressToken(std::wstring_view token) {
    if (isFirewallAddressKeyword(token)) return true;
    const size_t slash = token.find(L'/');
    if (slash != std::wstring_view::npos) {
        if (token.find(L'/', slash + 1) != std::wstring_view::npos) return false;
        const std::wstring_view lhs = token.substr(0, slash);
        const std::wstring_view rhs = token.substr(slash + 1);
        uint32_t ip4 = 0;
        if (parseIpv4(lhs, ip4)) {
            if (parsePrefixLength(rhs, 32)) return true;
            uint32_t mask4 = 0;
            return parseIpv4(rhs, mask4) && isValidIpv4Mask(mask4);
        }
        uint8_t ip6[16]{};
        return parseIpv6(lhs, ip6) && parsePrefixLength(rhs, 128);
    }
    const size_t dash = token.find(L'-');
    if (dash != std::wstring_view::npos) {
        if (token.find(L'-', dash + 1) != std::wstring_view::npos) return false;
        const std::wstring_view lhs = token.substr(0, dash);
        const std::wstring_view rhs = token.substr(dash + 1);
        uint32_t a4 = 0;
        uint32_t b4 = 0;
        if (parseIpv4(lhs, a4) && parseIpv4(rhs, b4)) return a4 <= b4;
        uint8_t a6[16]{};
        uint8_t b6[16]{};
        if (parseIpv6(lhs, a6) && parseIpv6(rhs, b6)) return std::memcmp(a6, b6, 16) <= 0;
        return false;
    }
    uint32_t ip4 = 0;
    uint8_t ip6[16]{};
    return parseIpv4(token, ip4) || parseIpv6(token, ip6);
}

int candidateTier(const FirewallRemoteAddressCandidate& c) {
    if (c.enabled && c.programPathMatches) return 0;
    if (!c.enabled && c.programPathMatches) return 1;
    if (c.enabled && !c.programPathMatches) return 2;
    return 3;
}

bool isUnrestrictedString(Bstr& val, const wchar_t* wildcard = L"*") {
    return !val || !*val || _wcsicmp(val, wildcard) == 0;
}

bool collectRemoteAddressCandidate(INetFwRule* rule,
                                   const std::wstring& programPath,
                                   long expectedProtocol,
                                   std::vector<FirewallRemoteAddressCandidate>& out) {
    if (!rule) return false;
    NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    long proto = 0;
    if (FAILED(rule->get_Direction(&dir))) return false;
    if (FAILED(rule->get_Action(&action))) return false;
    if (FAILED(rule->get_Protocol(&proto))) return false;
    if (dir != NET_FW_RULE_DIR_IN || action != NET_FW_ACTION_ALLOW || proto != expectedProtocol) {
        return true;
    }

    VARIANT_BOOL enabled = VARIANT_FALSE;
    Bstr app;
    Bstr remoteAddrs;
    if (FAILED(rule->get_Enabled(&enabled))) return false;
    if (FAILED(rule->get_ApplicationName(app.put()))) return false;
    if (FAILED(rule->get_RemoteAddresses(remoteAddrs.put()))) return false;

    FirewallRemoteAddressCandidate candidate;
    candidate.enabled = (enabled == VARIANT_TRUE);
    candidate.programPathMatches = pathsEqual(app, programPath);
    if (remoteAddrs && *remoteAddrs) candidate.remoteAddresses.assign(remoteAddrs);
    out.push_back(std::move(candidate));
    return true;
}

bool ruleMatches(INetFwRule* rule,
                 const std::wstring& programPath,
                 long protocol,
                 std::wstring_view expectedLocalPorts) {
    if (!rule) return false;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
    NET_FW_ACTION action = NET_FW_ACTION_BLOCK;
    long proto = 0;
    long profiles = 0;
    Bstr app;
    Bstr localPorts;
    Bstr remotePorts;
    Bstr localAddrs;
    Bstr remoteAddrs;
    Bstr serviceName;
    Bstr ifaceTypes;
    if (FAILED(rule->get_Enabled(&enabled)) || enabled != VARIANT_TRUE) return false;
    if (FAILED(rule->get_Direction(&dir)) || dir != NET_FW_RULE_DIR_IN) return false;
    if (FAILED(rule->get_Action(&action)) || action != NET_FW_ACTION_ALLOW) return false;
    if (FAILED(rule->get_Protocol(&proto)) || proto != protocol) return false;
    if (FAILED(rule->get_Profiles(&profiles)) || (profiles & kAllProfiles) != kAllProfiles) return false;
    if (FAILED(rule->get_ApplicationName(app.put())) || !pathsEqual(app, programPath)) return false;
    if (FAILED(rule->get_LocalPorts(localPorts.put())) ||
        !firewallLocalPortsMatch(localPorts ? std::wstring_view(localPorts) : std::wstring_view{}, expectedLocalPorts)) {
        return false;
    }
    if (FAILED(rule->get_RemotePorts(remotePorts.put())) || !isUnrestrictedString(remotePorts)) return false;
    if (FAILED(rule->get_LocalAddresses(localAddrs.put())) || !isUnrestrictedString(localAddrs)) return false;
    if (FAILED(rule->get_RemoteAddresses(remoteAddrs.put())) ||
        !normalizeFirewallRemoteAddresses(remoteAddrs ? std::wstring_view(remoteAddrs)
                                                      : std::wstring_view{})
             .has_value()) {
        return false;
    }
    if (FAILED(rule->get_ServiceName(serviceName.put())) || !isUnrestrictedString(serviceName)) return false;
    if (FAILED(rule->get_InterfaceTypes(ifaceTypes.put())) || !isUnrestrictedString(ifaceTypes, L"All")) return false;
    VARIANT ifaces;
    VariantInit(&ifaces);
    const HRESULT ifHr = rule->get_Interfaces(&ifaces);
    const bool unrestrictedIfaces = SUCCEEDED(ifHr) && (ifaces.vt == VT_EMPTY || ifaces.vt == VT_NULL);
    VariantClear(&ifaces);
    if (!unrestrictedIfaces) return false;
    return true;
}

ComPtr<INetFwRule> buildAllowRule(const wchar_t* name,
                                  const std::wstring& programPath,
                                  long protocol,
                                  const std::wstring& localPorts,
                                  const std::wstring& remoteAddresses,
                                  CreateFirewallRuleFn createRule,
                                  void* createRuleCtx) {
    ComPtr<INetFwRule> rule;
    const HRESULT createHr =
        createRule ? static_cast<HRESULT>(createRule(createRuleCtx, &rule))
                   : CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&rule));
    if (FAILED(createHr) || !rule) {
        return {};
    }
    Bstr bName(name);
    Bstr bApp(programPath);
    if (!bName || !bApp) return {};
    if (FAILED(rule->put_Name(bName))) return {};
    if (FAILED(rule->put_ApplicationName(bApp))) return {};
    if (FAILED(rule->put_Protocol(protocol))) return {};
    if (!localPorts.empty() && localPorts != L"*") {
        Bstr bPorts(localPorts);
        if (!bPorts || FAILED(rule->put_LocalPorts(bPorts))) return {};
    }
    if (!remoteAddresses.empty() && remoteAddresses != L"*") {
        Bstr bRemote(remoteAddresses);
        if (!bRemote || FAILED(rule->put_RemoteAddresses(bRemote))) return {};
    }
    if (FAILED(rule->put_Direction(NET_FW_RULE_DIR_IN))) return {};
    if (FAILED(rule->put_Action(NET_FW_ACTION_ALLOW))) return {};
    if (FAILED(rule->put_Profiles(NET_FW_PROFILE2_ALL))) return {};
    if (FAILED(rule->put_Enabled(VARIANT_TRUE))) return {};
    return rule;
}

bool replaceAllowRule(INetFwRules* rules,
                      const std::vector<ComPtr<INetFwRule>>& existing,
                      const wchar_t* name,
                      const std::wstring& programPath,
                      long protocol,
                      const std::wstring& localPorts,
                      const std::wstring& remoteAddresses,
                      CreateFirewallRuleFn createRule,
                      void* createRuleCtx) {
    auto rule = buildAllowRule(name, programPath, protocol, localPorts, remoteAddresses,
                               createRule, createRuleCtx);
    if (!rule || FAILED(rules->Add(rule.Get()))) return false;
    if (existing.empty()) return true;

    Bstr legacyName(kLegacyRuleName);
    if (!legacyName) return false;
    for (const auto& stale : existing) {
        if (FAILED(stale->put_Name(legacyName)) || FAILED(rules->Remove(legacyName))) return false;
    }
    return true;
}

} // namespace

bool isOwnedFirewallRuleName(std::wstring_view name) {
    if (name.empty()) return false;
    const std::wstring s(name);
    return _wcsicmp(s.c_str(), kLegacyRuleName) == 0 ||
           _wcsicmp(s.c_str(), kUdpRuleName) == 0 ||
           _wcsicmp(s.c_str(), kTcpRuleName) == 0;
}

std::wstring formatDirectTcpLocalPorts(uint16_t port) {
    if (!isValidDirectPort(port)) return {};
    return std::to_wstring(port);
}

bool firewallLocalPortsMatch(std::wstring_view actual, std::wstring_view expected) {
    const std::wstring act(actual);
    const std::wstring exp(expected);
    if (exp.empty() || exp == L"*") {
        return act.empty() || _wcsicmp(act.c_str(), L"*") == 0;
    }
    return _wcsicmp(act.c_str(), exp.c_str()) == 0;
}

std::optional<std::wstring> normalizeFirewallRemoteAddresses(std::wstring_view raw) {
    const std::wstring_view trimmed = trimAsciiSpace(raw);
    if (trimmed.empty()) return std::wstring{};

    std::vector<std::wstring> tokens;
    bool hasWildcard = false;
    size_t tokenCount = 0;
    size_t start = 0;
    for (;;) {
        const size_t comma = trimmed.find(L',', start);
        const std::wstring_view part = trimAsciiSpace(
            comma == std::wstring_view::npos ? trimmed.substr(start)
                                             : trimmed.substr(start, comma - start));
        if (part.empty()) return std::nullopt;
        for (wchar_t ch : part) {
            if (ch < 0x20 || ch == 0x7F || isAsciiSpace(ch)) return std::nullopt;
        }
        ++tokenCount;
        if (part == L"*") {
            hasWildcard = true;
        } else {
            if (!isValidRemoteAddressToken(part)) return std::nullopt;
            appendUniqueToken(tokens, part);
        }
        if (comma == std::wstring_view::npos) break;
        start = comma + 1;
    }

    if (hasWildcard) {
        if (tokenCount != 1) return std::nullopt;
        return std::wstring{};
    }
    return joinTokens(tokens);
}

std::wstring selectPreservedFirewallRemoteAddresses(
    const std::vector<FirewallRemoteAddressCandidate>& candidates) {
    for (int tier = 0; tier < 4; ++tier) {
        bool foundValid = false;
        std::vector<std::wstring> mergedTokens;
        for (const auto& candidate : candidates) {
            if (candidateTier(candidate) != tier) continue;
            const auto normalized = normalizeFirewallRemoteAddresses(candidate.remoteAddresses);
            if (!normalized.has_value()) continue;
            foundValid = true;
            if (normalized->empty()) continue;

            size_t start = 0;
            for (;;) {
                const size_t comma = normalized->find(L',', start);
                const std::wstring_view token =
                    comma == std::wstring::npos
                        ? std::wstring_view(*normalized).substr(start)
                        : std::wstring_view(*normalized).substr(start, comma - start);
                appendUniqueToken(mergedTokens, token);
                if (comma == std::wstring::npos) break;
                start = comma + 1;
            }
        }
        if (foundValid) return joinTokens(mergedTokens);
    }
    return {};
}

bool syncFirewallRules(::INetFwRules* rules,
                       const std::wstring& targetProgramPath,
                       std::wstring_view tcpPortStr,
                       CreateFirewallRuleFn createRule,
                       void* createRuleCtx) {
    if (!rules) return false;
    const std::wstring target = fs::normalize(targetProgramPath);
    if (target.empty()) return false;

    ComPtr<IUnknown> unk;
    ComPtr<IEnumVARIANT> enumerator;
    if (FAILED(rules->get__NewEnum(&unk)) || !unk ||
        FAILED(unk.As(&enumerator)) || !enumerator) {
        return false;
    }

    int udpMatches = 0;
    std::vector<ComPtr<INetFwRule>> udpRules;
    int tcpMatches = 0;
    std::vector<ComPtr<INetFwRule>> tcpRules;
    bool udpReadError = false;
    bool tcpReadError = false;
    bool hasLegacy = false;
    std::vector<FirewallRemoteAddressCandidate> udpCandidates;
    std::vector<FirewallRemoteAddressCandidate> tcpCandidates;

    VARIANT var;
    VariantInit(&var);
    ULONG fetched = 0;
    for (;;) {
        const HRESULT nextHr = enumerator->Next(1, &var, &fetched);
        if (FAILED(nextHr)) {
            VariantClear(&var);
            return false;
        }
        if (nextHr != S_OK || fetched != 1) break;
        if (var.vt != VT_DISPATCH || !var.pdispVal) {
            VariantClear(&var);
            return false;
        }
        ComPtr<INetFwRule> rule;
        if (FAILED(var.pdispVal->QueryInterface(IID_PPV_ARGS(&rule))) || !rule) {
            VariantClear(&var);
            return false;
        }
        Bstr name;
        if (FAILED(rule->get_Name(name.put()))) {
            VariantClear(&var);
            return false;
        }
        if (name && *name) {
            if (_wcsicmp(name, kLegacyRuleName) == 0) {
                hasLegacy = true;
            } else if (_wcsicmp(name, kUdpRuleName) == 0) {
                udpRules.push_back(rule);
                if (!collectRemoteAddressCandidate(rule.Get(), target,
                                                   NET_FW_IP_PROTOCOL_UDP,
                                                   udpCandidates)) {
                    udpReadError = true;
                }
                if (ruleMatches(rule.Get(), target, NET_FW_IP_PROTOCOL_UDP, L"*")) {
                    ++udpMatches;
                }
            } else if (_wcsicmp(name, kTcpRuleName) == 0) {
                tcpRules.push_back(rule);
                if (!collectRemoteAddressCandidate(rule.Get(), target,
                                                   NET_FW_IP_PROTOCOL_TCP,
                                                   tcpCandidates)) {
                    tcpReadError = true;
                }
                if (!tcpPortStr.empty() &&
                    ruleMatches(rule.Get(), target, NET_FW_IP_PROTOCOL_TCP, tcpPortStr)) {
                    ++tcpMatches;
                }
            }
        }
        VariantClear(&var);
    }
    VariantClear(&var);

    if (hasLegacy) removeRulesByName(rules, kLegacyRuleName);

    bool ok = true;
    if (udpRules.size() != 1 || udpMatches != 1) {
        if (udpReadError) {
            ok = false;
        } else {
            const std::wstring preservedRemote =
                selectPreservedFirewallRemoteAddresses(udpCandidates);
            ok = replaceAllowRule(rules, udpRules, kUdpRuleName, target, NET_FW_IP_PROTOCOL_UDP, L"*",
                                  preservedRemote, createRule, createRuleCtx) &&
                 ok;
        }
    }
    if (tcpPortStr.empty()) {
        if (!tcpRules.empty()) removeRulesByName(rules, kTcpRuleName);
    } else if (tcpRules.size() != 1 || tcpMatches != 1) {
        if (tcpReadError) {
            ok = false;
        } else {
            const std::wstring preservedRemote =
                selectPreservedFirewallRemoteAddresses(tcpCandidates);
            ok = replaceAllowRule(rules, tcpRules, kTcpRuleName, target, NET_FW_IP_PROTOCOL_TCP,
                                  std::wstring(tcpPortStr), preservedRemote, createRule,
                                  createRuleCtx) &&
                 ok;
        }
    }
    return ok;
}

bool ensureFirewallRules(const std::wstring& programPath, std::optional<uint16_t> directTcpPort) {
    if (!isProcessElevated()) return false;
    std::wstring target = fs::normalize(programPath.empty() ? currentExePath() : programPath);
    if (target.empty()) return false;

    uint16_t tcpPort = 0;
    if (directTcpPort.has_value()) {
        tcpPort = isValidDirectPort(*directTcpPort) ? *directTcpPort : 0;
    } else {
        const auto cfg = loadDirectConfig();
        if (cfg.enabled && isValidDirectPort(cfg.port)) tcpPort = cfg.port;
    }
    const std::wstring tcpPortStr = formatDirectTcpLocalPorts(tcpPort);

    ComScope com;
    if (!com.ok) return false;
    auto rules = openFirewallRules();
    if (!rules) return false;
    return syncFirewallRules(rules.Get(), target, tcpPortStr);
}

bool requestElevatedFirewallSync() {
    if (isProcessElevated()) return ensureFirewallRules();
    const std::wstring exe = currentExePath();
    if (exe.empty()) return false;
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = L"--sync-firewall";
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return false;
    if (!sei.hProcess) return true;
    const DWORD wait = WaitForSingleObject(sei.hProcess, 15000);
    DWORD code = 1;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    return wait == WAIT_OBJECT_0 && code == 0;
}

bool removeFirewallRules() {
    if (!isProcessElevated()) return false;
    ComScope com;
    if (!com.ok) return false;
    auto rules = openFirewallRules();
    if (!rules) return false;
    removeRulesByName(rules.Get(), kLegacyRuleName);
    removeRulesByName(rules.Get(), kUdpRuleName);
    removeRulesByName(rules.Get(), kTcpRuleName);
    return true;
}

} // namespace tv
