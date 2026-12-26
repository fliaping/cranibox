#include "Firewall.h"
#include "WinFs.h"
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <netfw.h>
#include <wrl/client.h>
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

bool isUnrestrictedString(Bstr& val, const wchar_t* wildcard = L"*") {
    return !val || !*val || _wcsicmp(val, wildcard) == 0;
}

bool ruleMatches(INetFwRule* rule, const std::wstring& programPath, long protocol) {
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
    if (FAILED(rule->get_LocalPorts(localPorts.put())) || !isUnrestrictedString(localPorts)) return false;
    if (FAILED(rule->get_RemotePorts(remotePorts.put())) || !isUnrestrictedString(remotePorts)) return false;
    if (FAILED(rule->get_LocalAddresses(localAddrs.put())) || !isUnrestrictedString(localAddrs)) return false;
    if (FAILED(rule->get_RemoteAddresses(remoteAddrs.put())) || !isUnrestrictedString(remoteAddrs)) return false;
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

bool addAllowRule(INetFwRules* rules, const wchar_t* name, const std::wstring& programPath, long protocol) {
    ComPtr<INetFwRule> rule;
    if (FAILED(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&rule))) || !rule) {
        return false;
    }
    Bstr bName(name);
    Bstr bApp(programPath);
    if (!bName || !bApp) return false;
    if (FAILED(rule->put_Name(bName))) return false;
    if (FAILED(rule->put_ApplicationName(bApp))) return false;
    if (FAILED(rule->put_Protocol(protocol))) return false;
    if (FAILED(rule->put_Direction(NET_FW_RULE_DIR_IN))) return false;
    if (FAILED(rule->put_Action(NET_FW_ACTION_ALLOW))) return false;
    if (FAILED(rule->put_Profiles(NET_FW_PROFILE2_ALL))) return false;
    if (FAILED(rule->put_Enabled(VARIANT_TRUE))) return false;
    return SUCCEEDED(rules->Add(rule.Get()));
}

} // namespace

bool ensureFirewallRules(const std::wstring& programPath) {
    if (!isProcessElevated()) return false;
    std::wstring target = fs::normalize(programPath.empty() ? currentExePath() : programPath);
    if (target.empty()) return false;

    ComScope com;
    if (!com.ok) return false;
    auto rules = openFirewallRules();
    if (!rules) return false;

    int udpMatches = 0;
    int udpTotal = 0;
    int tcpMatches = 0;
    int tcpTotal = 0;
    bool hasLegacy = false;
    std::vector<ComPtr<INetFwRule>> blockRules;

    ComPtr<IUnknown> unk;
    if (SUCCEEDED(rules->get__NewEnum(&unk)) && unk) {
        ComPtr<IEnumVARIANT> enumerator;
        if (SUCCEEDED(unk.As(&enumerator)) && enumerator) {
            VARIANT var;
            VariantInit(&var);
            ULONG fetched = 0;
            while (enumerator->Next(1, &var, &fetched) == S_OK && fetched == 1) {
                if (var.vt == VT_DISPATCH && var.pdispVal) {
                    ComPtr<INetFwRule> rule;
                    if (SUCCEEDED(var.pdispVal->QueryInterface(IID_PPV_ARGS(&rule))) && rule) {
                        Bstr name;
                        if (SUCCEEDED(rule->get_Name(name.put())) && name && *name) {
                            if (_wcsicmp(name, kLegacyRuleName) == 0) {
                                hasLegacy = true;
                            } else if (_wcsicmp(name, kUdpRuleName) == 0) {
                                ++udpTotal;
                                if (ruleMatches(rule.Get(), target, NET_FW_IP_PROTOCOL_UDP)) ++udpMatches;
                            } else if (_wcsicmp(name, kTcpRuleName) == 0) {
                                ++tcpTotal;
                                if (ruleMatches(rule.Get(), target, NET_FW_IP_PROTOCOL_TCP)) ++tcpMatches;
                            } else {
                                NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
                                NET_FW_ACTION action = NET_FW_ACTION_ALLOW;
                                VARIANT_BOOL enabled = VARIANT_FALSE;
                                Bstr app;
                                if (SUCCEEDED(rule->get_Enabled(&enabled)) && enabled == VARIANT_TRUE &&
                                    SUCCEEDED(rule->get_Direction(&dir)) && dir == NET_FW_RULE_DIR_IN &&
                                    SUCCEEDED(rule->get_Action(&action)) && action == NET_FW_ACTION_BLOCK &&
                                    SUCCEEDED(rule->get_ApplicationName(app.put())) && pathsEqual(app, target)) {
                                    blockRules.push_back(rule);
                                }
                            }
                        }
                    }
                }
                VariantClear(&var);
            }
            VariantClear(&var);
        }
    }

    if (hasLegacy) removeRulesByName(rules.Get(), kLegacyRuleName);
    for (auto& blockRule : blockRules) blockRule->put_Enabled(VARIANT_FALSE);

    bool ok = true;
    if (udpTotal != 1 || udpMatches != 1) {
        removeRulesByName(rules.Get(), kUdpRuleName);
        ok = addAllowRule(rules.Get(), kUdpRuleName, target, NET_FW_IP_PROTOCOL_UDP) && ok;
    }
    if (tcpTotal != 1 || tcpMatches != 1) {
        removeRulesByName(rules.Get(), kTcpRuleName);
        ok = addAllowRule(rules.Get(), kTcpRuleName, target, NET_FW_IP_PROTOCOL_TCP) && ok;
    }
    return ok;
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
