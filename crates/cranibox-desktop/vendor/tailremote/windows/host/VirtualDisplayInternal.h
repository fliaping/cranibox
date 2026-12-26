#pragma once
#include <windows.h>
#include <string>

namespace tv::vdd::detail {
bool runHiddenProcess(const std::wstring& exe, const std::wstring& cmdLine, DWORD timeoutMs, DWORD* exitCodeOut = nullptr);
} // namespace tv::vdd::detail
