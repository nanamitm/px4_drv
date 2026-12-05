// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <windows.h>

namespace installer_theme {
enum class Mode { Light = 0, Dark = 1, System = 2 };
void initialize(Mode mode = Mode::System);
void shutdown();
void apply(HWND window);
void set_mode(Mode mode);
Mode mode();
}
