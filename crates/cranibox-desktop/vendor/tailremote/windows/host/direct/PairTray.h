#pragma once
#include <atomic>
#include <string>
#include <string_view>
#include <cstdint>

namespace tv {
bool canPrompt(uint32_t pid);
void runPairTray(const std::atomic_bool& quitting, uint16_t port, const std::wstring& keyPath = {},
                 std::string_view language = "system");
}
