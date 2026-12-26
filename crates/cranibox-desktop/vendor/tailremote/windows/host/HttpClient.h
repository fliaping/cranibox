#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace tv::http {

bool getString(const std::wstring& url,
               std::string& body,
               std::string& error,
               const wchar_t* userAgent = L"TailRemote/1.0",
               const wchar_t* extraHeaders = L"Accept: application/json\r\nCache-Control: no-cache\r\n",
               size_t maxBytes = 2 * 1024 * 1024,
               int connectTimeoutMs = 10000,
               int recvTimeoutMs = 15000);

bool downloadFile(const std::wstring& url,
                  const std::wstring& dest,
                  std::string& error,
                  const wchar_t* userAgent = L"TailRemote/1.0",
                  uint64_t maxBytes = 256ULL * 1024ULL * 1024ULL,
                  int connectTimeoutMs = 10000,
                  int recvTimeoutMs = 30000,
                  const std::function<void(uint64_t downloaded, uint64_t total)>& onProgress = nullptr);

} // namespace tv::http
