#pragma once
#include "Json.h"
#include <functional>
#include <string>

namespace tv::settings {

// Thread-safe read of %LOCALAPPDATA%\TailRemote\settings.json (returns {} on missing/corrupt).
JsonDoc read();

// Thread-safe atomic read-modify-write of %LOCALAPPDATA%\TailRemote\settings.json.
// Holds a process-wide mutex across read -> mutate -> atomic temp-file replace.
bool update(const std::function<void(MutJsonVal)>& mutate, std::string* err = nullptr);

} // namespace tv::settings
