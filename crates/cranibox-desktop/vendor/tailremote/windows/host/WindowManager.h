#pragma once
#include "media/Desktop.h"
#include <cstdint>
#include <string>
#include <vector>

namespace tv {

// [CraniBox] Cross-display window inspection and scheduling for multi-monitor /
// extended-virtual-display workflows on Windows.
struct ManagedWindowInfo {
    std::string id;
    std::string app;
    std::string title;
    std::string displayId;
    std::string displayName;
    bool focused = false;
};

struct WindowMoveResult {
    int moved = 0;
    std::string app;
    std::string error;
};

std::vector<ManagedWindowInfo> listVisibleWindows(const std::vector<Display>& outputs);

WindowMoveResult moveWindowToDisplay(const std::vector<Display>& outputs,
                                     const std::string& windowId,
                                     const std::string& targetDisplayId,
                                     bool focus = true);

WindowMoveResult moveFocusedWindowToDisplay(const std::vector<Display>& outputs,
                                            const std::string& targetDisplayId);

WindowMoveResult moveAllWindowsToDisplay(const std::vector<Display>& outputs,
                                         const std::string& sourceDisplayId,
                                         const std::string& targetDisplayId);

} // namespace tv
