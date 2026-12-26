#pragma once
#include <string>

namespace tv {

bool ensureFirewallRules(const std::wstring& programPath = {});
bool removeFirewallRules();

} // namespace tv
