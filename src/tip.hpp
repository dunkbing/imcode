#pragma once

#include "imgui.h"
#include "platform.hpp"
#include <cstdarg>

// a hover tooltip. none on phones: a finger is a hover while it presses, so every tap would show one
inline void tip(const char* fmt, ...) {
    if (TARGET_OS_IPHONE) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    ImGui::SetTooltipV(fmt, args);
    va_end(args);
}
