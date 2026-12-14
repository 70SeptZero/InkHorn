#pragma once
#include <iosfwd>
#include <windows.h>

namespace pb {
void writeDisplayEnvironment(std::ostream &out);
void traceWindow(const char *event, HWND window, WPARAM detail = 0);
}
