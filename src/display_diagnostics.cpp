#include "display_diagnostics.hpp"
#include "runtime_trace.hpp"
#include <dxgi.h>
#include <shellscalingapi.h>
#include <wrl/client.h>
#include <iomanip>
#include <ostream>
#include <string>
#include <vector>

namespace pb {
namespace {
std::string utf8(const wchar_t *s) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string result(n ? n : 1, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, s, -1, result.data(), n, nullptr, nullptr);
    result.pop_back();
    return result;
}
void desktop(std::ostream &out, const char *label, HDESK handle) {
    wchar_t name[256]{};
    DWORD bytes{};
    const bool ok = handle && GetUserObjectInformationW(handle, UOI_NAME, name, sizeof(name), &bytes);
    out << label << '=' << (ok ? utf8(name) : "unavailable") << '\n';
}
BOOL CALLBACK monitor(HMONITOR h, HDC, LPRECT, LPARAM context) {
    auto &out = *reinterpret_cast<std::ostream *>(context);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(h, &info);
    UINT x{}, y{};
    const auto dpiResult = GetDpiForMonitor(h, MDT_EFFECTIVE_DPI, &x, &y);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
    const auto &r = info.rcMonitor;
    out << "MONITOR " << utf8(info.szDevice) << " handle=" << reinterpret_cast<INT_PTR>(h)
        << " primary=" << bool(info.dwFlags & MONITORINFOF_PRIMARY)
        << " rect=" << r.left << ',' << r.top << ',' << r.right << ',' << r.bottom
        << " dpi=" << x << ',' << y << " dpi_hr=" << long(dpiResult)
        << " mode=" << mode.dmPelsWidth << 'x' << mode.dmPelsHeight << " hz=" << mode.dmDisplayFrequency << '\n';
    return TRUE;
}
}
void writeDisplayEnvironment(std::ostream &out) {
    out << "Display diagnostics v1; physical coordinates; no document paths/contents\n";
    desktop(out, "thread_desktop", GetThreadDesktop(GetCurrentThreadId()));
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    desktop(out, "input_desktop", input);
    if (input) CloseDesktop(input);
    wchar_t version[128]{};
    for (const auto *key : {L"DisplayVersion", L"CurrentBuild", L"UBR"}) {
        DWORD size = sizeof(version), type{};
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", key,
                        RRF_RT_ANY, &type, version, &size) == ERROR_SUCCESS) {
            out << utf8(key) << '=';
            if (type == REG_DWORD) out << *reinterpret_cast<DWORD *>(version);
            else out << utf8(version);
            out << '\n';
        }
    }
    EnumDisplayMonitors(nullptr, nullptr, monitor, reinterpret_cast<LPARAM>(&out));
    Microsoft::WRL::ComPtr<IDXGIFactory> factory;
    if (SUCCEEDED(CreateDXGIFactory(IID_PPV_ARGS(&factory)))) {
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
            if (factory->EnumAdapters(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            if (!adapter) break;
            DXGI_ADAPTER_DESC desc{};
            adapter->GetDesc(&desc);
            LARGE_INTEGER driver{};
            adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver);
            out << "ADAPTER " << utf8(desc.Description) << " luid=" << desc.AdapterLuid.HighPart << ':'
                << desc.AdapterLuid.LowPart << " driver=" << HIWORD(driver.HighPart) << '.'
                << LOWORD(driver.HighPart) << '.' << HIWORD(driver.LowPart) << '.' << LOWORD(driver.LowPart) << '\n';
            for (UINT j = 0;; ++j) {
                Microsoft::WRL::ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(j, &output) == DXGI_ERROR_NOT_FOUND) break;
                if (!output) break;
                DXGI_OUTPUT_DESC d{};
                output->GetDesc(&d);
                out << " OUTPUT " << utf8(d.DeviceName) << " attached=" << d.AttachedToDesktop << '\n';
            }
        }
    }
    UINT32 pathCount{}, modeCount{};
    LONG result = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (!result) result = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    out << "QueryDisplayConfig=" << result << '\n';
    if (!result) for (UINT32 i = 0; i < pathCount; ++i) {
        const auto &p = paths[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), p.sourceInfo.adapterId, p.sourceInfo.id};
        DisplayConfigGetDeviceInfo(&source.header);
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), p.targetInfo.adapterId, p.targetInfo.id};
        DisplayConfigGetDeviceInfo(&target.header);
        out << "PATH " << utf8(source.viewGdiDeviceName) << " target=" << utf8(target.monitorFriendlyDeviceName)
            << " source_luid=" << p.sourceInfo.adapterId.HighPart << ':' << p.sourceInfo.adapterId.LowPart
            << " target_luid=" << p.targetInfo.adapterId.HighPart << ':' << p.targetInfo.adapterId.LowPart
            << " output_technology=" << p.targetInfo.outputTechnology
            << " refresh=" << p.targetInfo.refreshRate.Numerator << '/' << p.targetInfo.refreshRate.Denominator << '\n';
    }
    out.flush();
}
void traceWindow(const char *event, HWND window, WPARAM detail) {
    RECT r{}, c{};
    GetWindowRect(window, &r);
    GetClientRect(window, &c);
    runtimeEvent(RuntimeThread::Ui, event, int64_t(reinterpret_cast<INT_PTR>(window)), int64_t(detail));
    runtimeEvent(RuntimeThread::Ui, "window.xy", r.left, r.top);
    runtimeEvent(RuntimeThread::Ui, "window.wh", r.right - r.left, r.bottom - r.top);
    POINT origin{}; ClientToScreen(window, &origin);
    runtimeEvent(RuntimeThread::Ui, "window.client-origin", origin.x, origin.y);
    runtimeEvent(RuntimeThread::Ui, "window.client-size", c.right, c.bottom);
    runtimeEvent(RuntimeThread::Ui, "window.dpi-zoomed", GetDpiForWindow(window), IsZoomed(window));
    runtimeEvent(RuntimeThread::Ui, "window.monitor-iconic", int64_t(reinterpret_cast<INT_PTR>(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST))), IsIconic(window));
}
}
