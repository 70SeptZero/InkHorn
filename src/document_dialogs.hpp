#pragma once
#include "pdf_engine.hpp"
#include <windows.h>
#include <optional>

namespace pb {
bool requestPassword(HWND owner, const std::wstring &name, bool retry,
                     const std::function<void(std::wstring_view)> &submit);
std::optional<PrintRequest> requestPrint(HWND owner, const std::wstring &name, int pages, int current,
                                         int rotation, bool annotations);
RECT printArea(Size points, int width, int height, int dpiX, int dpiY, bool fit);
} // namespace pb
