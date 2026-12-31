#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct INetFwRule;
struct INetFwRules;

namespace tv {

struct FirewallRemoteAddressCandidate {
    bool enabled = false;
    bool programPathMatches = false;
    std::wstring remoteAddresses;
};

using CreateFirewallRuleFn = long (*)(void* ctx, ::INetFwRule** outRule);

bool isOwnedFirewallRuleName(std::wstring_view name);
std::wstring formatDirectTcpLocalPorts(uint16_t port);
bool firewallLocalPortsMatch(std::wstring_view actual, std::wstring_view expected);
std::optional<std::wstring> normalizeFirewallRemoteAddresses(std::wstring_view raw);
std::wstring selectPreservedFirewallRemoteAddresses(
    const std::vector<FirewallRemoteAddressCandidate>& candidates);
bool syncFirewallRules(::INetFwRules* rules,
                       const std::wstring& targetProgramPath,
                       std::wstring_view tcpPortStr,
                       CreateFirewallRuleFn createRule = nullptr,
                       void* createRuleCtx = nullptr);

bool ensureFirewallRules(const std::wstring& programPath = {},
                         std::optional<uint16_t> directTcpPort = std::nullopt);
bool requestElevatedFirewallSync();
bool removeFirewallRules();

} // namespace tv
