#include "document_dialogs.hpp"
#include <commdlg.h>
#include <stdexcept>

namespace pb {
namespace {
struct PasswordPrompt {
    std::wstring caption;
    bool retry;
    const std::function<void(std::wstring_view)> &submit;
};
INT_PTR CALLBACK passwordProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        auto &prompt = *reinterpret_cast<PasswordPrompt *>(l);
        SetWindowLongPtrW(h, DWLP_USER, l);
        SetWindowTextW(h, prompt.caption.c_str());
        if (prompt.retry) SetDlgItemTextW(h, 411, L"密码错误，请重新输入");
        SendDlgItemMessageW(h, 412, EM_SETLIMITTEXT, 512, 0);
        return TRUE;
    }
    if (m == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
        if (LOWORD(w) == IDOK) {
            wchar_t buffer[513]{};
            int n = GetDlgItemTextW(h, 412, buffer, int(std::size(buffer)));
            if (!n) return TRUE;
            auto &prompt = *reinterpret_cast<PasswordPrompt *>(GetWindowLongPtrW(h, DWLP_USER));
            prompt.submit({buffer, size_t(n)});
            SecureZeroMemory(buffer, sizeof(buffer));
        }
        SetDlgItemTextW(h, 412, L"");
        EndDialog(h, LOWORD(w));
        return TRUE;
    }
    return FALSE;
}
struct PrintOptions { bool fit, annotations; };
INT_PTR CALLBACK optionsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_INITDIALOG) {
        SetWindowLongPtrW(h, DWLP_USER, l);
        auto &o = *reinterpret_cast<PrintOptions *>(l);
        CheckDlgButton(h, 421, o.fit ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(h, 422, o.annotations ? BST_CHECKED : BST_UNCHECKED);
        return TRUE;
    }
    if (m == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
        auto &o = *reinterpret_cast<PrintOptions *>(GetWindowLongPtrW(h, DWLP_USER));
        o.fit = IsDlgButtonChecked(h, 421) == BST_CHECKED;
        o.annotations = IsDlgButtonChecked(h, 422) == BST_CHECKED;
        EndDialog(h, LOWORD(w));
        return TRUE;
    }
    return FALSE;
}
struct Spool {
    HDC dc{};
    bool started{};
    ~Spool() {
        if (started) AbortDoc(dc);
        if (dc) DeleteDC(dc);
    }
    void send(const std::wstring &name, bool fit, bool last, Size size, const Bitmap &bitmap) {
        if (!started) {
            DOCINFOW doc{sizeof(doc)};
            doc.lpszDocName = name.c_str();
            if (StartDocW(dc, &doc) <= 0) throw std::runtime_error("打印任务未启动或已取消。");
            started = true;
        }
        if (StartPage(dc) <= 0) throw std::runtime_error("打印机未接受此页。");
        RECT area = printArea(size, GetDeviceCaps(dc, HORZRES), GetDeviceCaps(dc, VERTRES),
                              GetDeviceCaps(dc, LOGPIXELSX), GetDeviceCaps(dc, LOGPIXELSY), fit);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = bitmap.width;
        info.bmiHeader.biHeight = -bitmap.height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        int lines = StretchDIBits(dc, area.left, area.top, area.right - area.left, area.bottom - area.top,
                                  0, 0, bitmap.width, bitmap.height, bitmap.pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
        if (lines == 0 || lines == -1 || EndPage(dc) <= 0) throw std::runtime_error("打印页面失败。");
        if (last) {
            if (EndDoc(dc) <= 0) throw std::runtime_error("打印任务未能完成。");
            started = false;
        }
    }
};
} // namespace

RECT printArea(Size points, int width, int height, int dpiX, int dpiY, bool fit) {
    double w = points.w * dpiX / 72., h = points.h * dpiY / 72.;
    if (width <= 0 || height <= 0 || !(w > 0 && h > 0) || !std::isfinite(w + h))
        throw std::runtime_error("打印纸张或页面尺寸无效。");
    double factor = fit ? std::min(width / w, height / h) : 1.;
    if (w * factor > 1e8 || h * factor > 1e8) throw std::runtime_error("打印尺寸过大。");
    int cx = std::max(1, int(std::round(w * factor))), cy = std::max(1, int(std::round(h * factor)));
    int x = (width - cx) / 2, y = (height - cy) / 2;
    return {x, y, x + cx, y + cy};
}

bool requestPassword(HWND owner, const std::wstring &name, bool retry,
                     const std::function<void(std::wstring_view)> &submit) {
    PasswordPrompt prompt{L"打开加密 PDF · " + name, retry, submit};
    return DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(410), owner, passwordProc,
                           reinterpret_cast<LPARAM>(&prompt)) == IDOK;
}

std::optional<PrintRequest> requestPrint(HWND owner, const std::wstring &name, int pages, int current,
                                         int rotation, bool annotations) {
    PrintOptions options{true, annotations};
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(420), owner, optionsProc,
                        reinterpret_cast<LPARAM>(&options)) != IDOK) return {};
    PRINTDLGW dlg{sizeof(dlg)};
    dlg.hwndOwner = owner;
    dlg.Flags = PD_RETURNDC | PD_USEDEVMODECOPIESANDCOLLATE | PD_NOSELECTION | PD_HIDEPRINTTOFILE;
    dlg.nCopies = dlg.nMinPage = 1;
    dlg.nMaxPage = WORD(std::min(pages, 65535));
    dlg.nFromPage = dlg.nToPage = WORD(std::min(current + 1, 65535));
    auto spool = std::make_shared<Spool>();
    bool accepted = PrintDlgW(&dlg) != FALSE;
    auto error = accepted ? 0 : CommDlgExtendedError();
    spool->dc = dlg.hDC;
    if (dlg.hDevMode) GlobalFree(dlg.hDevMode);
    if (dlg.hDevNames) GlobalFree(dlg.hDevNames);
    if (!accepted || !dlg.hDC) {
        if (error) MessageBoxW(owner, L"无法打开打印对话框，请确认已安装打印机。", L"打印", MB_ICONWARNING);
        return {};
    }
    int first = 0, last = pages - 1;
    if (dlg.Flags & PD_PAGENUMS) {
        first = int(dlg.nFromPage) - 1;
        last = int(dlg.nToPage) - 1;
    }
    return PrintRequest{first, last, rotation, options.annotations,
        [spool, name, last, fit = options.fit](int page, Size size, const Bitmap &bitmap) {
            spool->send(name, fit, page == last, size, bitmap);
        }};
}
} // namespace pb
