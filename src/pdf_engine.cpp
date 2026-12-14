#include "pdf_engine.hpp"
#include "runtime_trace.hpp"
#include <atomic>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <windows.h>
#if INKHORN_WITH_PDFIUM
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_doc.h>
#include <unordered_set>
#include <fpdf_progressive.h>
#include <fpdf_save.h>
#include <fpdf_signature.h>
#include <fpdf_text.h>
#include <fpdfview.h>
#endif

namespace pb {
namespace {
std::string utf8(const std::filesystem::path &p) {
    auto s = p.u8string();
    return {s.begin(), s.end()};
}
std::wstring widen(const std::string &s) {
    if (s.empty())
        return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring r(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), r.data(), n);
    return r;
}
// Never put the password in DocumentInfo, UI history, logs or recovery files.
struct PdfSecret {
    std::vector<char> bytes;
    explicit PdfSecret(std::wstring_view value) {
        if (value.empty()) return;
        int n = WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0, nullptr, nullptr);
        bytes.resize(n + 1);
        WideCharToMultiByte(CP_UTF8, 0, value.data(), int(value.size()), bytes.data(), n, nullptr, nullptr);
    }
    const char *get() const { return bytes.empty() ? nullptr : bytes.data(); }
    ~PdfSecret() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); }
};
struct Finally {
    std::function<void()> f;
    ~Finally() {
        if (f)
            f();
    }
};
} // namespace
bool webLinkAllowed(const std::wstring &url) {
    if (url.size() > 8192 || url.size() < 8)
        return false;
    const size_t start = !_wcsnicmp(url.c_str(), L"https://", 8) ? 8 :
                         !_wcsnicmp(url.c_str(), L"http://", 7) ? 7 : 0;
    if (!start || url.find_first_of(L"\\\"<>") != std::wstring::npos ||
        std::any_of(url.begin(), url.end(), [](wchar_t c) { return c <= 32 || c == 127 || iswspace(c); }))
        return false;
    auto host = url.substr(start, url.find_first_of(L"/?#", start) - start);
    if (host.empty() || host.find_first_of(L"@%") != std::wstring::npos)
        return false;
    auto colon = host.find(L':', host.front() == L'[' ? host.find(L']') : 0);
    if (colon != std::wstring::npos) {
        auto port = host.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of(L"0123456789") != std::wstring::npos ||
            std::stoi(port) > 65535)
            return false;
        host.resize(colon);
    }
    if (host.empty()) return false;
    if (host.front() == L'[')
        return host.size() > 3 && host.back() == L']' &&
               host.substr(1, host.size() - 2).find_first_not_of(L"0123456789abcdefABCDEF:.") == std::wstring::npos;
    return host.front() != L'.' && host.find_first_of(L"[]:") == std::wstring::npos;
}

struct PdfEngine::Impl {
    Callback callback;
    std::mutex mutex;
    std::condition_variable cv;
    struct Task {
        int type{};
        uint64_t id{};
        std::function<void()> run;
        uint64_t ticket{};
    };
    std::deque<Task> queue;
    bool stopping{};
    std::thread worker;
    std::map<uint64_t, std::shared_ptr<std::atomic_bool>> renderCancellation, thumbnailCancellation;
#if INKHORN_WITH_PDFIUM
#define PB_API_LIST(X)                                                                                       \
    X(FPDF_InitLibraryWithConfig)                                                                            \
    X(FPDF_DestroyLibrary)                                                                                   \
    X(FPDF_LoadDocument)                                                                                     \
    X(FPDF_CloseDocument)                                                                                    \
    X(FPDF_GetPageCount)                                                                                     \
    X(FPDF_LoadPage) X(FPDF_ClosePage) X(FPDF_GetPageWidthF) X(FPDF_GetPageHeightF) X(FPDFBitmap_Create)     \
        X(FPDFBitmap_Destroy) X(FPDFBitmap_FillRect) X(FPDFBitmap_GetBuffer) X(FPDFBitmap_GetStride)         \
            X(FPDF_RenderPageBitmap) X(FPDFPage_GetAnnotCount) X(FPDFPage_GetAnnot) X(FPDFPage_CloseAnnot)   \
                X(FPDFAnnot_GetStringValue) X(FPDFAnnot_SetStringValue) X(FPDFAnnot_SetFlags)                \
                    X(FPDFAnnot_GetFlags) X(FPDFPage_RemoveAnnot) X(FPDFPage_CreateAnnot)                    \
                        X(FPDFAnnot_SetRect) X(FPDFAnnot_AddInkStroke) X(FPDFPageObj_CreateNewPath)          \
                            X(FPDFPath_MoveTo) X(FPDFPath_LineTo) X(FPDFPath_Close) X(FPDFPath_SetDrawMode)  \
                                X(FPDFPageObj_SetFillColor) X(FPDFPageObj_SetBlendMode)                      \
                                    X(FPDFAnnot_AppendObject) X(FPDFPageObj_Destroy) X(FPDF_SaveAsCopy)      \
                                        X(FPDF_DeviceToPage) X(FPDFAnnot_SetAP) X(FPDF_GetDocPermissions)    \
                                            X(FPDF_GetSignatureCount) X(FPDF_RenderPageBitmap_Start)         \
                                                X(FPDF_RenderPage_Continue) X(FPDF_RenderPage_Close) \
    X(FPDFText_LoadPage) X(FPDFText_ClosePage) X(FPDFText_CountChars) X(FPDFText_GetUnicode) \
    X(FPDFText_GetCharBox) X(FPDFText_GetFontSize) X(FPDF_PageToDevice) \
    X(FPDF_GetLastError) X(FPDF_GetSecurityHandlerRevision) X(FPDFAnnot_GetSubtype) X(FPDFAnnot_GetRect) \
    X(FPDFAnnot_SetColor) X(FPDFAnnot_AppendAttachmentPoints) \
    X(FPDFBookmark_GetFirstChild) X(FPDFBookmark_GetNextSibling) X(FPDFBookmark_GetTitle) \
    X(FPDFBookmark_GetDest) X(FPDFBookmark_GetAction) X(FPDFBookmark_GetCount) \
    X(FPDFAction_GetType) X(FPDFAction_GetDest) X(FPDFAction_GetURIPath) \
    X(FPDFDest_GetDestPageIndex) X(FPDFDest_GetView) X(FPDFDest_GetLocationInPage) \
    X(FPDFLink_GetLinkAtPoint) X(FPDFLink_GetDest) X(FPDFLink_GetAction) X(FPDFLink_GetAnnot) \
    X(FPDFPage_GetRotation) X(FPDFPage_SetRotation)
    struct Api {
#define PB_DECLARE(name) decltype(&::name) name{};
        PB_API_LIST(PB_DECLARE)
#undef PB_DECLARE
        HMODULE dll{};
        void load() {
#ifdef INKHORN_DYNAMIC_PDFIUM
            wchar_t explicitPath[32768]{};
            GetEnvironmentVariableW(L"INKHORN_PDFIUM_DLL", explicitPath, 32768);
            dll = LoadLibraryExW(explicitPath[0] ? explicitPath : L"pdfium.dll", nullptr,
                                 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!dll)
                throw std::runtime_error(
                    "PDFium DLL could not be loaded. Set INKHORN_PDFIUM_DLL to its full path.");
#define PB_LOAD(name)                                                                                        \
    name = reinterpret_cast<decltype(name)>(GetProcAddress(dll, #name));                                     \
    if (!name)                                                                                               \
        throw std::runtime_error("Missing PDFium API: " #name);
#else
#define PB_LOAD(name) name = &::name;
#endif
            PB_API_LIST(PB_LOAD)
#undef PB_LOAD
            FPDF_LIBRARY_CONFIG config{};
            config.version = 2;
            FPDF_InitLibraryWithConfig(&config);
        }
    } api;
    struct Doc {
        FPDF_DOCUMENT handle{};
        DocumentInfo info;
        std::shared_ptr<PdfSecret> password;
        // PDF coordinates of the displayed origin and the ends of the two axes.
        struct Frame { Point origin, right, bottom; };
        std::vector<Frame> frames;
        std::filesystem::file_time_type time;
        uintmax_t bytes{};
    };
    std::map<uint64_t, Doc> docs;
    bool ready{};
    std::string ownData(FPDF_ANNOTATION a) {
        auto n = api.FPDFAnnot_GetStringValue(a, "PdfBoardInkData", nullptr, 0);
        if (n < 4 || n > 32 * 1024 * 1024)
            return {};
        std::vector<unsigned short> data((n + 1) / 2);
        if (api.FPDFAnnot_GetStringValue(a, "PdfBoardInkData", data.data(), n) != n)
            return {};
        std::string s;
        s.reserve(data.size());
        for (auto c : data) {
            if (!c)
                break;
            if (c > 127)
                return {};
            s.push_back(char(c));
        }
        return s;
    }
    Destination destination(const Doc &d, FPDF_DEST dest, FPDF_ACTION action) {
        // PDFium's link destination accessor may also return remote GoToR targets.
        if (action && api.FPDFAction_GetType(action) != PDFACTION_GOTO)
            return {};
        if (!dest && action)
            dest = api.FPDFAction_GetDest(d.handle, action);
        int page = dest ? api.FPDFDest_GetDestPageIndex(d.handle, dest) : -1;
        if (page < 0 || page >= int(d.frames.size()))
            return {};
        const auto [origin, right, bottom] = d.frames[page];
        FPDF_BOOL hasX{}, hasY{}, hasZoom{};
        float x{}, y{}, zoom{};
        if (!api.FPDFDest_GetLocationInPage(dest, &hasX, &hasY, &hasZoom, &x, &y, &zoom)) {
            unsigned long count{};
            float values[4]{};
            auto mode = api.FPDFDest_GetView(dest, &count, values);
            if ((mode == PDFDEST_VIEW_FITH || mode == PDFDEST_VIEW_FITBH) && count) {
                hasY = true;
                y = values[0];
            } else if ((mode == PDFDEST_VIEW_FITV || mode == PDFDEST_VIEW_FITBV) && count) {
                hasX = true;
                x = values[0];
            } else if (mode == PDFDEST_VIEW_FITR && count == 4) {
                hasX = hasY = true;
                x = values[0];
                y = values[3];
            }
        }
        // Project onto the displayed page axes, including CropBox and rotation.
        auto project = [&](Point end, double extent) {
            const double dx = end.x - origin.x, dy = end.y - origin.y;
            const double value = ((hasX ? x - origin.x : 0) * dx + (hasY ? y - origin.y : 0) * dy)
                                 / (dx * dx + dy * dy);
            return std::isfinite(value) ? std::clamp(value, 0., 1.) * extent : 0.;
        };
        return {page, project(right, d.info.pages[page].w), project(bottom, d.info.pages[page].h)};
    }
    void readOutline(Doc &d) {
        std::unordered_set<FPDF_BOOKMARK> visited;
        auto walk = [&](auto &&self, FPDF_BOOKMARK parent, int depth) -> void {
            for (auto b = api.FPDFBookmark_GetFirstChild(d.handle, parent); b;
                 b = api.FPDFBookmark_GetNextSibling(d.handle, b)) {
                if (depth >= 64 || visited.size() >= 10000 || !visited.insert(b).second) {
                    d.info.outlineLimited = true;
                    return;
                }
                auto bytes = api.FPDFBookmark_GetTitle(b, nullptr, 0);
                std::wstring title;
                if (bytes >= 4 && bytes <= 4096 && bytes % 2 == 0) {
                    title.resize(bytes / 2);
                    api.FPDFBookmark_GetTitle(b, title.data(), bytes);
                    title.pop_back();
                }
                auto target = destination(d, api.FPDFBookmark_GetDest(d.handle, b), api.FPDFBookmark_GetAction(b));
                d.info.chapters.push_back({title.empty() ? L"未命名章节" : std::move(title), depth, target,
                                           api.FPDFBookmark_GetCount(b) > 0});
                self(self, b, depth + 1);
            }
        };
        walk(walk, nullptr, 0);
    }
    void resolveLink(Doc &d, int page, Point point, Result &result) {
        if (!d.handle || page < 0 || page >= int(d.info.pages.size()))
            return;
        auto p = api.FPDF_LoadPage(d.handle, page);
        if (!p) return;
        Finally end{[&] { api.FPDF_ClosePage(p); }};
        auto q = toPdf(p, d.info.pages[page], point);
        auto link = api.FPDFLink_GetLinkAtPoint(p, q.x, q.y);
        if (!link) return;
        auto annot = api.FPDFLink_GetAnnot(p, link);
        if (!annot) return;
        Finally close{[&] { api.FPDFPage_CloseAnnot(annot); }};
        if (api.FPDFAnnot_GetFlags(annot) & (FPDF_ANNOT_FLAG_HIDDEN | FPDF_ANNOT_FLAG_NOVIEW | FPDF_ANNOT_FLAG_INVISIBLE))
            return;
        auto action = api.FPDFLink_GetAction(link);
        result.destination = destination(d, api.FPDFLink_GetDest(d.handle, link), action);
        if (result.destination.page >= 0) return;
        result.error = L"链接目标无效或类型不受支持";
        if (!action || api.FPDFAction_GetType(action) != PDFACTION_URI) return;
        auto bytes = api.FPDFAction_GetURIPath(d.handle, action, nullptr, 0);
        if (bytes < 2 || bytes > 8193) return;
        std::string raw(bytes, '\0');
        if (api.FPDFAction_GetURIPath(d.handle, action, raw.data(), bytes) != bytes) return;
        raw.pop_back();
        auto url = widen(raw);
        if (webLinkAllowed(url)) {
            result.url = std::move(url);
            result.error.clear();
        }
    }
    static const wchar_t *reviewKind(int subtype) {
        switch (subtype) {
        case FPDF_ANNOT_TEXT: return L"便笺";
        case FPDF_ANNOT_FREETEXT: return L"文本框";
        case FPDF_ANNOT_HIGHLIGHT: return L"高亮";
        case FPDF_ANNOT_UNDERLINE: return L"下划线";
        case FPDF_ANNOT_INK: return L"手写";
        case FPDF_ANNOT_SQUIGGLY: return L"波浪线";
        case FPDF_ANNOT_STRIKEOUT: return L"删除线";
        case FPDF_ANNOT_STAMP: return L"图章";
        case FPDF_ANNOT_LINE: case FPDF_ANNOT_SQUARE: case FPDF_ANNOT_CIRCLE:
        case FPDF_ANNOT_POLYGON: case FPDF_ANNOT_POLYLINE: return L"图形";
        case FPDF_ANNOT_CARET: return L"插入符";
        default: return nullptr;
        }
    }
    void collectNote(Doc &d, int index, FPDF_PAGE page, FPDF_ANNOTATION annot) {
        auto label = reviewKind(api.FPDFAnnot_GetSubtype(annot));
        FS_RECTF box{};
        if (!label || d.info.notes.size() >= 50000 || !api.FPDFAnnot_GetRect(annot, &box)) return;
        auto size = d.info.pages[index];
        int x{}, y{}, u{}, v{};
        int w = int(size.w * 100), h = int(size.h * 100);
        if (!api.FPDF_PageToDevice(page, 0, 0, w, h, 0, box.left, box.top, &x, &y) ||
            !api.FPDF_PageToDevice(page, 0, 0, w, h, 0, box.right, box.bottom, &u, &v)) return;
        std::wstring title = label;
        auto bytes = api.FPDFAnnot_GetStringValue(annot, "Contents", nullptr, 0);
        if (bytes >= 4 && bytes <= 4096 && bytes % 2 == 0) {
            std::wstring contents(bytes / 2, L'\0');
            api.FPDFAnnot_GetStringValue(annot, "Contents", reinterpret_cast<unsigned short *>(contents.data()), bytes);
            contents.pop_back();
            title += L" · " + contents.substr(0, 128);
        }
        d.info.notes.push_back({index, {std::min(x,u) / 100., std::min(y,v) / 100.,
                                       std::max(x,u) / 100., std::max(y,v) / 100.}, std::move(title)});
    }
    void read(Doc &d) {
        d.info.printAllowed = (api.FPDF_GetDocPermissions(d.handle) & (1u << 2)) != 0;
        auto count = api.FPDF_GetPageCount(d.handle);
        if (count <= 0)
            throw std::runtime_error("PDF 没有可读取的页面。");
        d.info.pages.clear();
        d.info.strokes.clear();
        for (int i = 0; i < count; ++i) {
            auto p = api.FPDF_LoadPage(d.handle, i);
            if (!p)
                throw std::runtime_error("无法读取 PDF 页面。");
            Finally end{[&] { api.FPDF_ClosePage(p); }};
            Size size{api.FPDF_GetPageWidthF(p), api.FPDF_GetPageHeightF(p)};
            d.info.pages.push_back(size);
            auto corner = [&](int x, int y) {
                Point point;
                api.FPDF_DeviceToPage(p, 0, 0, 1, 1, 0, x, y, &point.x, &point.y);
                return point;
            };
            d.frames.push_back({corner(0, 0), corner(1, 0), corner(0, 1)});
            for (int j = 0; j < api.FPDFPage_GetAnnotCount(p); ++j) {
                auto a = api.FPDFPage_GetAnnot(p, j);
                if (!a)
                    continue;
                Stroke s;
                if (decode(ownData(a), s)) {
                    s.page = i;
                    d.info.strokes.push_back(std::move(s));
                } else collectNote(d, i, p, a);
                api.FPDFPage_CloseAnnot(a);
            }
        }
        d.time = std::filesystem::last_write_time(d.info.path);
        d.bytes = std::filesystem::file_size(d.info.path);
        d.info.sourceStamp = d.time.time_since_epoch().count();
        d.info.sourceSize = d.bytes;
    }
    void openDoc(uint64_t id, const std::filesystem::path &path, std::shared_ptr<PdfSecret> password) {
        if (!ready)
            throw std::runtime_error("PDF 引擎初始化失败。");
        Doc d;
        d.password = std::move(password);
        d.info.id = id;
        d.info.path = std::filesystem::absolute(path);
        d.handle = api.FPDF_LoadDocument(utf8(d.info.path).c_str(), d.password->get());
        if (!d.handle && api.FPDF_GetLastError() == FPDF_ERR_PASSWORD) {
            auto r = std::make_shared<Result>();
            r->type = Result::Type::Password;
            r->document = id;
            if (d.password->get()) r->error = L"密码错误，请重试。";
            callback(r);
            return;
        }
        if (!d.handle)
            throw std::runtime_error("无法打开 PDF，请检查文件是否损坏或没有访问权限。");
        try {
            read(d);
            readOutline(d);
        } catch (...) {
            api.FPDF_CloseDocument(d.handle);
            throw;
        }
        if (docs.contains(id))
            api.FPDF_CloseDocument(docs.at(id).handle);
        docs[id] = std::move(d);
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Opened;
        r->document = id;
        auto &info = docs.at(id).info;
        auto chapters = std::move(info.chapters);
        auto notes = std::move(info.notes);
        r->info = info;
        r->info.chapters = std::move(chapters);
        r->info.notes = std::move(notes);
        callback(r);
    }
    void renderPage(uint64_t id, int index, double scale, bool includeSavedAnnotations, uint64_t ticket,
                    const std::shared_ptr<std::atomic_bool> &cancel, bool thumbnail = false) {
        if (cancel->load())
            return;
        auto &d = docs.at(id);
        if (index < 0 || index >= int(d.info.pages.size()))
            return;
        auto size = d.info.pages[index];
        scale = thumbnail ? 320. / std::max({1., size.w, size.h}) : std::clamp(scale, .1, 4.0);
        int w = std::max(1, int(std::ceil(size.w * scale))), h = std::max(1, int(std::ceil(size.h * scale)));
        if (int64_t(w) * h > 32000000)
            throw std::runtime_error("该页面在当前倍率下超出安全位图大小，请降低缩放比例。");
        auto p = api.FPDF_LoadPage(d.handle, index);
        if (!p)
            throw std::runtime_error("无法渲染该页面。");
        Finally pageEnd{[&] { api.FPDF_ClosePage(p); }};
        if (cancel->load())
            return;
        // This document is a rendering mirror only. Saving always opens a fresh source.
        for (int j = 0; j < api.FPDFPage_GetAnnotCount(p); ++j) {
            auto a = api.FPDFPage_GetAnnot(p, j);
            if (!a)
                continue;
            Stroke s;
            if (decode(ownData(a), s))
                api.FPDFAnnot_SetFlags(a, includeSavedAnnotations
                                              ? api.FPDFAnnot_GetFlags(a) & ~FPDF_ANNOT_FLAG_HIDDEN
                                              : api.FPDFAnnot_GetFlags(a) | FPDF_ANNOT_FLAG_HIDDEN);
            api.FPDFPage_CloseAnnot(a);
        }
        auto b = api.FPDFBitmap_Create(w, h, 0);
        if (!b)
            throw std::runtime_error("页面位图内存分配失败。");
        Finally bitmapEnd{[&] { api.FPDFBitmap_Destroy(b); }};
        api.FPDFBitmap_FillRect(b, 0, 0, w, h, 0xffffffff);
        struct PauseState {
            std::atomic_bool *cancel;
            ULONGLONG until;
        } state{cancel.get(), GetTickCount64() + 8};
        IFSDK_PAUSE pause{};
        pause.version = 1;
        pause.user = &state;
        pause.NeedToPauseNow = [](IFSDK_PAUSE *self) -> FPDF_BOOL {
            auto *state = static_cast<PauseState *>(self->user);
            return state->cancel->load() || GetTickCount64() >= state->until;
        };
        int status = api.FPDF_RenderPageBitmap_Start(b, p, 0, 0, w, h, 0, FPDF_ANNOT, &pause);
        Finally renderEnd{[&] { api.FPDF_RenderPage_Close(p); }};
        while (status == FPDF_RENDER_TOBECONTINUED && !cancel->load()) {
            state.until = GetTickCount64() + 8;
            status = api.FPDF_RenderPage_Continue(p, &pause);
        }
        if (cancel->load())
            return;
        if (status != FPDF_RENDER_DONE)
            throw std::runtime_error("页面渐进渲染失败。");
        auto r = std::make_shared<Result>();
        r->type = thumbnail ? Result::Type::Thumbnail : Result::Type::Rendered;
        r->document = id;
        if (thumbnail)
            r->navigationTicket = ticket;
        else
            r->renderTicket = ticket;
        r->bitmap = {id, index, w, h, scale, {}};
        r->bitmap.pixels.resize(size_t(w) * h * 4);
        auto *src = static_cast<uint8_t *>(api.FPDFBitmap_GetBuffer(b));
        int stride = api.FPDFBitmap_GetStride(b);
        for (int y = 0; y < h; ++y)
            std::copy_n(src + size_t(y) * stride, size_t(w) * 4, r->bitmap.pixels.data() + size_t(y) * w * 4);
        if (!cancel->load())
            callback(r);
    }
    void readText(uint64_t id, int index, uint64_t ticket, const std::wstring &query) {
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Text;
        r->document = id;
        r->textTicket = ticket;
        r->textPage = index;
        try {
            auto &d = docs.at(id);
            if (index < 0 || index >= int(d.info.pages.size()))
                throw std::runtime_error("文字页码无效。");
            auto p = api.FPDF_LoadPage(d.handle, index);
            if (!p)
                throw std::runtime_error("无法读取文字页面。");
            Finally pageEnd{[&] { api.FPDF_ClosePage(p); }};
            // Parse in the page's natural reading orientation. PDFium otherwise
            // reverses line/column ordering on pages with a /Rotate entry.
            int rotation = api.FPDFPage_GetRotation(p);
            if (rotation)
                api.FPDFPage_SetRotation(p, 0);
            auto t = api.FPDFText_LoadPage(p);
            if (rotation)
                api.FPDFPage_SetRotation(p, rotation);
            if (!t)
                throw std::runtime_error("无法读取 PDF 文字层。");
            Finally textEnd{[&] { api.FPDFText_ClosePage(t); }};
            int count = api.FPDFText_CountChars(t);
            if (count < 0 || count > 100000)
                throw std::runtime_error("该页文字过密，已跳过以限制内存与处理时间。");
            r->text = std::make_shared<PageText>();
            r->text->page = index;
            r->text->rotation = rotation & 3;
            r->text->boundariesKnown = true;
            r->text->copyAllowed = (api.FPDF_GetDocPermissions(d.handle) & (1u << 4)) != 0;
            r->text->characters.reserve(count);
            const auto size = d.info.pages[index];
            int width = std::max(1, int(size.w * 100)), height = std::max(1, int(size.h * 100));
            Bounds previous{};
            double previousEm = 0;
            bool havePrevious = false, lineBreak = false;
            for (int i = 0; i < count; ++i) {
                TextCharacter c;
                c.unicode = api.FPDFText_GetUnicode(t, i);
                if (c.unicode == U'\r' || c.unicode == U'\n')
                    lineBreak = true;
                double l = 0, right = 0, bottom = 0, top = 0;
                if (api.FPDFText_GetCharBox(t, i, &l, &right, &bottom, &top) &&
                    std::isfinite(l) && std::isfinite(right) && std::isfinite(bottom) && std::isfinite(top)) {
                    int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
                    if (api.FPDF_PageToDevice(p, 0, 0, width, height, 0, l, top, &x1, &y1) &&
                        api.FPDF_PageToDevice(p, 0, 0, width, height, 0, right, bottom, &x2, &y2)) {
                        c.box = {std::min(x1, x2) / 100.0, std::min(y1, y2) / 100.0,
                                 std::max(x1, x2) / 100.0, std::max(y1, y2) / 100.0};
                        c.visible = c.unicode && !textSpace(c.unicode) && c.box.r > c.box.l && c.box.b > c.box.t;
                        if (c.visible) {
                            // Paragraph geometry must be evaluated before page rotation.
                            Bounds flow{l, -top, right, -bottom};
                            double em = std::max({1.0, api.FPDFText_GetFontSize(t, i), top - bottom});
                            double h = std::max(em, previousEm);
                            c.paragraphBefore = lineBreak && havePrevious &&
                                (flow.t - previous.b > h * 1.2 || flow.t < previous.t - h ||
                                 flow.l > previous.r + h * 3);
                            previous = flow;
                            previousEm = em;
                            havePrevious = true;
                            lineBreak = false;
                        }
                    }
                }
                r->text->characters.push_back(c);
            }
            if (!query.empty())
                r->matches = findText(*r->text, query);
        } catch (const std::exception &e) {
            r->text.reset();
            r->error = widen(e.what());
        }
        callback(r);
    }
    Point toPdf(FPDF_PAGE page, Size size, Point q) {
        // Use the engine's page mapping, including CropBox, Rotate and UserUnit.
        double x = 0, y = 0;
        api.FPDF_DeviceToPage(page, 0, 0, std::max(1, int(size.w * 100)), std::max(1, int(size.h * 100)), 0,
                              int(std::round(q.x * 100)), int(std::round(q.y * 100)), &x, &y);
        return {x, y, q.width};
    }
    void writeStroke(FPDF_PAGE page, Size size, const Stroke &s) {
        if (s.points.empty())
            return;
        int subtype = s.kind == Kind::Rectangle
                          ? FPDF_ANNOT_SQUARE
                          : (s.kind == Kind::Ellipse ? FPDF_ANNOT_CIRCLE : FPDF_ANNOT_INK);
        if (s.kind == Kind::Highlight) subtype = FPDF_ANNOT_HIGHLIGHT;
        if (s.kind == Kind::Underline) subtype = FPDF_ANNOT_UNDERLINE;
        auto a = api.FPDFPage_CreateAnnot(page, subtype);
        if (!a)
            throw std::runtime_error("无法创建 PDF 批注。");
        Finally closeA{[&] { api.FPDFPage_CloseAnnot(a); }};
        auto g = geometry(s);
        Bounds b{1e30, 1e30, -1e30, -1e30};
        for (auto &c : g)
            for (auto &p : c) {
                p = toPdf(page, size, p);
                b.l = std::min(b.l, p.x);
                b.t = std::min(b.t, p.y);
                b.r = std::max(b.r, p.x);
                b.b = std::max(b.b, p.y);
            }
        if (s.kind == Kind::Highlight || s.kind == Kind::Underline) {
            auto a0 = s.points.front(), a1 = s.points.back();
            auto tl = toPdf(page, size, a0), tr = toPdf(page, size, {a1.x, a0.y});
            auto bl = toPdf(page, size, {a0.x, a1.y}), br = toPdf(page, size, a1);
            if ((a0.x < a1.x) != (a0.y < a1.y)) std::swap(tr, bl);
            FS_QUADPOINTSF quad{float(tl.x), float(tl.y), float(tr.x), float(tr.y),
                                float(bl.x), float(bl.y), float(br.x), float(br.y)};
            if (!api.FPDFAnnot_AppendAttachmentPoints(a, &quad) ||
                !api.FPDFAnnot_SetColor(a, FPDFANNOT_COLORTYPE_Color, s.color.r, s.color.g, s.color.b, s.color.a))
                throw std::runtime_error("无法写入文字标记。");
            b = {std::min(tl.x, br.x), std::min(tl.y, br.y), std::max(tl.x, br.x), std::max(tl.y, br.y)};
        }
        FS_RECTF rect{float(b.l - .02), float(b.b + .02), float(b.r + .02), float(b.t - .02)};
        if (!api.FPDFAnnot_SetRect(a, &rect))
            throw std::runtime_error("无法设置批注边界。");
        api.FPDFAnnot_SetFlags(a, FPDF_ANNOT_FLAG_PRINT);
        if (subtype == FPDF_ANNOT_INK) {
            std::vector<FS_POINTF> points;
            for (auto p : s.points) {
                p = toPdf(page, size, p);
                points.push_back({float(p.x), float(p.y)});
            }
            if (api.FPDFAnnot_AddInkStroke(a, points.data(), points.size()) < 0)
                throw std::runtime_error("无法写入笔迹轨迹。");
            auto obj = api.FPDFPageObj_CreateNewPath(float(g.front().front().x), float(g.front().front().y));
            if (!obj)
                throw std::runtime_error("无法生成笔迹矢量外观。");
            bool first = true;
            for (const auto &c : g) {
                if (!first)
                    api.FPDFPath_MoveTo(obj, float(c.front().x), float(c.front().y));
                first = false;
                for (size_t i = 1; i < c.size(); ++i)
                    api.FPDFPath_LineTo(obj, float(c[i].x), float(c[i].y));
                api.FPDFPath_Close(obj);
            }
            api.FPDFPath_SetDrawMode(obj, FPDF_FILLMODE_WINDING, 0);
            api.FPDFPageObj_SetFillColor(obj, s.color.r, s.color.g, s.color.b, s.color.a);
            // Same single-fill alpha semantics as the live Direct2D layer.
            if (s.kind == Kind::Marker)
                api.FPDFPageObj_SetBlendMode(obj, "Normal");
            if (!api.FPDFAnnot_AppendObject(a, obj)) {
                api.FPDFPageObj_Destroy(obj);
                throw std::runtime_error("无法写入批注外观。");
            }
        } else {
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            stream << std::setprecision(10) << (s.color.a < 255 && (s.kind == Kind::Highlight || s.kind == Kind::Underline) ? "q /GS gs " : "q ") << s.color.r / 255.0 << ' ' << s.color.g / 255.0 << ' '
                   << s.color.b / 255.0 << " rg\n";
            for (const auto &c : g) {
                stream << c[0].x << ' ' << c[0].y << " m\n";
                for (size_t i = 1; i < c.size(); ++i)
                    stream << c[i].x << ' ' << c[i].y << " l\n";
                stream << "h\n";
            }
            stream << "f Q";
            auto ap = widen(stream.str());
            if (!api.FPDFAnnot_SetAP(a, FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                                     reinterpret_cast<const unsigned short *>(ap.c_str())))
                throw std::runtime_error("无法设置形状外观。");
        }
        auto data = widen(encode(s)), name = std::to_wstring(s.id);
        if (!api.FPDFAnnot_SetStringValue(a, "PdfBoardInkData",
                                          reinterpret_cast<const unsigned short *>(data.c_str())) ||
            !api.FPDFAnnot_SetStringValue(a, "NM", reinterpret_cast<const unsigned short *>(name.c_str())))
            throw std::runtime_error("无法写入笔迹数据。");
    }
    void printDoc(uint64_t id, const std::vector<Stroke> &strokes, const PrintRequest &job) {
        const auto &d = docs.at(id);
        if (!job.output || job.first < 0 || job.last < job.first || job.last >= int(d.info.pages.size()) ||
            job.rotation < 0 || job.rotation > 3)
            throw std::runtime_error("打印范围无效。");
        if (std::filesystem::last_write_time(d.info.path) != d.time || std::filesystem::file_size(d.info.path) != d.bytes)
            throw std::runtime_error("文档已被外部修改，请重新打开后打印。");
        auto source = api.FPDF_LoadDocument(utf8(d.info.path).c_str(), d.password->get());
        if (!source) throw std::runtime_error("无法打开打印源文件。");
        Finally closeDoc{[&] { api.FPDF_CloseDocument(source); }};
        auto permissions = api.FPDF_GetDocPermissions(source);
        if (!(permissions & (1u << 2))) throw std::runtime_error("该文档不允许打印。");
        for (int index = job.first; index <= job.last; ++index) {
            auto page = api.FPDF_LoadPage(source, index);
            if (!page) throw std::runtime_error("无法加载打印页。");
            Finally closePage{[&] { api.FPDF_ClosePage(page); }};
            auto size = d.info.pages[index];
            if (job.annotations) {
                // Replace the last saved InkHorn layer with the live snapshot, exactly once.
                for (int j = api.FPDFPage_GetAnnotCount(page) - 1; j >= 0; --j) {
                    auto annot = api.FPDFPage_GetAnnot(page, j);
                    if (!annot) throw std::runtime_error("无法读取打印批注。");
                    Stroke old;
                    bool own = decode(ownData(annot), old);
                    api.FPDFPage_CloseAnnot(annot);
                    if (own && !api.FPDFPage_RemoveAnnot(page, j))
                        throw std::runtime_error("无法更新打印批注。");
                }
                for (const auto &stroke : strokes)
                    if (stroke.page == index) writeStroke(page, size, stroke);
            }
            if (job.rotation % 2) std::swap(size.w, size.h);
            if (!(size.w > 0 && size.h > 0 && std::isfinite(size.w + size.h)))
                throw std::runtime_error("打印页面尺寸无效。");
            double scale = std::min({(permissions & (1u << 11) ? 300. : 150.) / 72.,
                                     8000. / std::max(size.w, size.h), std::sqrt(16000000. / (size.w * size.h))});
            int w = std::max(1, int(std::round(size.w * scale))), h = std::max(1, int(std::round(size.h * scale)));
            auto bitmap = api.FPDFBitmap_Create(w, h, 0);
            if (!bitmap) throw std::runtime_error("无法分配打印图像。");
            Finally freeBitmap{[&] { api.FPDFBitmap_Destroy(bitmap); }};
            api.FPDFBitmap_FillRect(bitmap, 0, 0, w, h, 0xffffffff);
            api.FPDF_RenderPageBitmap(bitmap, page, 0, 0, w, h, job.rotation,
                                      FPDF_PRINTING | (job.annotations ? FPDF_ANNOT : 0));
            Bitmap output{id, index, w, h, scale, {}};
            output.pixels.resize(size_t(w) * h * 4);
            auto src = static_cast<uint8_t *>(api.FPDFBitmap_GetBuffer(bitmap));
            int stride = api.FPDFBitmap_GetStride(bitmap);
            for (int y = 0; y < h; ++y)
                std::copy_n(src + size_t(y) * stride, w * 4, output.pixels.data() + size_t(y) * w * 4);
            job.output(index, size, output);
        }
    }
    void saveDoc(uint64_t id, const std::vector<Stroke> &strokes, const std::string &fingerprint,
                 const std::filesystem::path &requested, bool clean = false) {
        auto &d = docs.at(id);
        if (std::filesystem::last_write_time(d.info.path) != d.time ||
            std::filesystem::file_size(d.info.path) != d.bytes)
            throw std::runtime_error(
                "原 PDF 已被外部修改，当前笔记仍保留。请先核对原文件与恢复记录，避免覆盖外部修改。");
        auto target = requested.empty() ? d.info.path : std::filesystem::absolute(requested);
        if (clean && (requested.empty() || target == d.info.path ||
                      (std::filesystem::exists(target) && std::filesystem::equivalent(target, d.info.path))))
            throw std::runtime_error("无批注副本必须使用其他文件名。");
        auto source = api.FPDF_LoadDocument(utf8(d.info.path).c_str(), d.password->get());
        if (!source)
            throw std::runtime_error("保存时无法重新打开原 PDF。");
        Finally closeSource{[&] {
            if (source)
                api.FPDF_CloseDocument(source);
        }};
        if (api.FPDF_GetSignatureCount(source) > 0)
            throw std::runtime_error("此 PDF 包含数字签名，本版本保护该文件，不直接写入可能影响签名的批注。");
        if (!(api.FPDF_GetDocPermissions(source) & (1u << 5)))
            throw std::runtime_error("该 PDF 的文档权限不允许添加批注。");
        for (int i = 0; i < int(d.info.pages.size()); ++i) {
            auto p = api.FPDF_LoadPage(source, i);
            if (!p)
                throw std::runtime_error("保存时无法读取页面。");
            Finally end{[&] { api.FPDF_ClosePage(p); }};
            for (int j = api.FPDFPage_GetAnnotCount(p) - 1; j >= 0; --j) {
                auto a = api.FPDFPage_GetAnnot(p, j);
                Stroke old;
                if (!a) throw std::runtime_error("无法读取页面批注。");
                const auto subtype = api.FPDFAnnot_GetSubtype(a);
                if (clean && subtype == FPDF_ANNOT_REDACT) {
                    api.FPDFPage_CloseAnnot(a);
                    throw std::runtime_error("存在尚未应用的密文标记，为避免暴露原文已停止导出。");
                }
                bool own = decode(ownData(a), old) || (clean && (reviewKind(subtype) || subtype == FPDF_ANNOT_POPUP));
                if (a)
                    api.FPDFPage_CloseAnnot(a);
                if (own && !api.FPDFPage_RemoveAnnot(p, j))
                    throw std::runtime_error("无法更新原有笔记批注。");
            }
            for (const auto &s : strokes)
                if (s.page == i)
                    writeStroke(p, d.info.pages[i], s);
        }
        auto temp = target;
        temp += L".inkhorn-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                std::to_wstring(GetTickCount64()) + L".tmp";
        HANDLE file =
            CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::runtime_error("无法创建保存临时文件，请检查目录权限和文件占用。");
        bool keep = false;
        Finally cleanup{[&] {
            if (file != INVALID_HANDLE_VALUE)
                CloseHandle(file);
            if (!keep)
                DeleteFileW(temp.c_str());
        }};
        struct Writer : FPDF_FILEWRITE {
            HANDLE file;
        };
        Writer writer{};
        writer.version = 1;
        writer.file = file;
        writer.WriteBlock = [](FPDF_FILEWRITE *self, const void *data, unsigned long size) -> int {
            auto *w = static_cast<Writer *>(self);
            DWORD written = 0;
            return WriteFile(w->file, data, size, &written, nullptr) && written == size;
        };
        if (!api.FPDF_SaveAsCopy(source, &writer, FPDF_NO_INCREMENTAL) || !FlushFileBuffers(file))
            throw std::runtime_error("保存失败，可能是磁盘已满或读写错误；原文件尚未替换。");
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
        api.FPDF_CloseDocument(source);
        source = nullptr;
        auto check = api.FPDF_LoadDocument(utf8(temp).c_str(), d.password->get());
        if (!check)
            throw std::runtime_error("保存的 PDF 未通过重新打开校验，原文件尚未替换。");
        bool valid = api.FPDF_GetPageCount(check) == int(d.info.pages.size());
        if (api.FPDF_GetSecurityHandlerRevision(d.handle) >= 0 && api.FPDF_GetSecurityHandlerRevision(check) < 0)
            valid = false;
        api.FPDF_CloseDocument(check);
        if (!valid)
            throw std::runtime_error("保存校验发现页数或加密状态不一致，原文件尚未替换。");
        if (std::filesystem::last_write_time(d.info.path) != d.time ||
            std::filesystem::file_size(d.info.path) != d.bytes)
            throw std::runtime_error("保存期间原 PDF 发生外部变化，已停止替换原文件。");
        if (!clean) {
            api.FPDF_CloseDocument(d.handle);
            d.handle = nullptr;
        }
        const bool exists = std::filesystem::exists(target);
        BOOL replaced = exists ? ReplaceFileW(target.c_str(), temp.c_str(), nullptr, 0, nullptr, nullptr)
                               : MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH);
        if (!replaced) {
            const auto error = GetLastError();
            if (!clean) d.handle = api.FPDF_LoadDocument(utf8(d.info.path).c_str(), d.password->get());
            throw std::runtime_error("无法替换目标文件（Windows 错误 " + std::to_string(error) +
                                     "），请检查占用或另存到有写入权限的位置。");
        }
        keep = true;
        if (clean) return;
        d.info.path = target;
        d.handle = api.FPDF_LoadDocument(utf8(target).c_str(), d.password->get());
        if (!d.handle)
            throw std::runtime_error("PDF 已写入，但重新打开失败，请保留恢复记录并检查目标文件。");
        d.info.strokes = strokes;
        d.time = std::filesystem::last_write_time(target);
        d.bytes = std::filesystem::file_size(target);
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Saved;
        r->document = id;
        r->saveFingerprint = fingerprint;
        r->path = target;
        r->sourceStamp = d.time.time_since_epoch().count();
        r->sourceSize = d.bytes;
        callback(r);
    }
#endif
    explicit Impl(Callback cb) : callback(std::move(cb)) {
        worker = std::thread([this] {
#if INKHORN_WITH_PDFIUM
            try {
                api.load();
                ready = true;
            } catch (const std::exception &e) {
                failure(0, e.what());
            }
#endif
            for (;;) {
                Task t;
                {
                    std::unique_lock lock(mutex);
                    cv.wait(lock, [&] { return stopping || !queue.empty(); });
                    if (stopping && queue.empty())
                        break;
                    t = std::move(queue.front());
                    queue.pop_front();
                }
                try {
                    RuntimeStage stage(RuntimeThread::Pdf, t.type == 0   ? "pdf.open"
                                                           : t.type == 1 ? "pdf.render"
                                                           : t.type == 2 ? "pdf.save"
                                                           : t.type == 4 ? "pdf.text"
                                                           : t.type == 5 ? "pdf.thumbnail"
                                                           : t.type == 6 ? "pdf.link"
                                                           : t.type == 7 ? "pdf.print"
                                                                         : "pdf.close");
                    t.run();
                } catch (const std::exception &e) {
                    failure(t.id, e.what(), t.ticket);
                }
            }
#if INKHORN_WITH_PDFIUM
            for (auto &[id, d] : docs) {
                (void)id;
                if (d.handle)
                    api.FPDF_CloseDocument(d.handle);
            }
            if (ready)
                api.FPDF_DestroyLibrary();
            if (api.dll)
                FreeLibrary(api.dll);
#endif
        });
    }
    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            for (auto &[id, cancel] : renderCancellation) {
                (void)id;
                cancel->store(true);
            }
            for (auto &[id, cancel] : thumbnailCancellation) {
                (void)id;
                cancel->store(true);
            }
            std::erase_if(queue, [](const Task &task) { return task.type == 1 || (task.type >= 4 && task.type <= 6); });
        }
        cv.notify_one();
        worker.join();
    }
    void failure(uint64_t id, const std::string &message, uint64_t ticket = 0) {
        auto r = std::make_shared<Result>();
        r->document = id;
        r->renderTicket = ticket;
        r->error = L"操作未完成：" + widen(message);
        callback(r);
    }
    void cancelThumbnailLocked(uint64_t id) {
        if (auto i = thumbnailCancellation.find(id); i != thumbnailCancellation.end()) {
            i->second->store(true);
            thumbnailCancellation.erase(i);
        }
        std::erase_if(queue, [&](const Task &t) { return t.type == 5 && t.id == id; });
    }
    void post(int type, uint64_t id, std::function<void()> task, uint64_t ticket = 0,
              std::shared_ptr<std::atomic_bool> cancel = {}) {
        std::lock_guard lock(mutex);
        if (stopping)
            return;
        if (type == 1 || type == 3) {
            auto previous = renderCancellation.find(id);
            if (previous != renderCancellation.end())
                previous->second->store(true);
            if (cancel)
                renderCancellation[id] = std::move(cancel);
            else
                renderCancellation.erase(id);
            std::erase_if(queue, [&](const Task &t) { return t.type == 1 && t.id == id; });
        }
        if (type == 5 || type == 3) {
            cancelThumbnailLocked(id);
            if (cancel) thumbnailCancellation[id] = std::move(cancel);
        }
        if (type == 6 || type == 3)
            std::erase_if(queue, [&](const Task &t) { return t.type == 6 && t.id == id; });
        // Rendering, links and saving take priority over text and thumbnails.
        if (type == 3)
            std::erase_if(queue, [&](const Task &t) { return t.type == 4 && t.id == id; });
        auto background = [](int kind) { return kind == 4 || kind == 5; };
        auto position = background(type) ? queue.end() : std::find_if(queue.begin(), queue.end(),
                                            [&](const Task &t) { return background(t.type); });
        queue.insert(position, {type, id, std::move(task), ticket});
        cv.notify_one();
    }
};
PdfEngine::PdfEngine(Callback cb) : impl_(std::make_unique<Impl>(std::move(cb))) {}
PdfEngine::~PdfEngine() = default;
void PdfEngine::open(uint64_t id, const std::filesystem::path &path, std::wstring_view password) {
    impl_->post(0, id, [this, id, path, secret = std::make_shared<PdfSecret>(password)] {
#if INKHORN_WITH_PDFIUM
        impl_->openDoc(id, path, secret);
#else
    (void)path;impl_->failure(id,"This is UI preview only. Build the release preset with PDFium to read PDFs.");
#endif
    });
}
void PdfEngine::render(uint64_t id, int page, double scale, bool includeSavedAnnotations, uint64_t ticket) {
    auto cancel = std::make_shared<std::atomic_bool>(false);
    impl_->post(
        1, id,
        [this, id, page, scale, includeSavedAnnotations, ticket, cancel] {
#if INKHORN_WITH_PDFIUM
            impl_->renderPage(id, page, scale, includeSavedAnnotations, ticket, cancel);
#else
            (void)id;
            (void)page;
            (void)scale;
#endif
        },
        ticket, cancel);
}
void PdfEngine::link(uint64_t id, int page, Point point, uint64_t ticket) {
    impl_->post(6, id, [this, id, page, point, ticket] {
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Link;
        r->document = id;
        r->navigationTicket = ticket;
#if INKHORN_WITH_PDFIUM
        try {
            impl_->resolveLink(impl_->docs.at(id), page, point, *r);
        } catch (const std::exception &) {
            r->error = L"无法读取链接";
        }
#endif
        impl_->callback(r);
    });
}
void PdfEngine::thumbnail(uint64_t id, int page, uint64_t ticket) {
    auto cancel = std::make_shared<std::atomic_bool>(false);
    impl_->post(5, id, [this, id, page, ticket, cancel] {
#if INKHORN_WITH_PDFIUM
        try {
            impl_->renderPage(id, page, 1, false, ticket, cancel, true);
            return;
        } catch (const std::exception &) {
            // A missing preview must not change save/close state.
        }
#endif
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Thumbnail;
        r->document = id;
        r->bitmap.page = page;
        r->navigationTicket = ticket;
        impl_->callback(r);
    }, 0, cancel);
}
void PdfEngine::cancelThumbnail(uint64_t id) {
    std::lock_guard lock(impl_->mutex);
    impl_->cancelThumbnailLocked(id);
}
void PdfEngine::cancelRender(uint64_t id) {
    std::lock_guard lock(impl_->mutex);
    if (auto found = impl_->renderCancellation.find(id); found != impl_->renderCancellation.end())
        found->second->store(true);
    std::erase_if(impl_->queue, [&](const auto &task) { return task.type == 1 && task.id == id; });
}
void PdfEngine::text(uint64_t id, int page, uint64_t ticket, const std::wstring &query) {
    impl_->post(4, id, [this, id, page, ticket, query] {
#if INKHORN_WITH_PDFIUM
        impl_->readText(id, page, ticket, query);
#else
        auto r = std::make_shared<Result>();
        r->type = Result::Type::Text;
        r->document = id;
        r->textPage = page;
        r->textTicket = ticket;
        r->error = L"PDF support is disabled.";
        impl_->callback(r);
        (void)query;
#endif
    });
}
void PdfEngine::cancelText(uint64_t id) {
    std::lock_guard lock(impl_->mutex);
    std::erase_if(impl_->queue, [&](const auto &task) { return task.type == 4 && task.id == id; });
}
void PdfEngine::save(uint64_t id, std::vector<Stroke> strokes, std::string fp,
                     const std::filesystem::path &target) {
    impl_->post(2, id, [this, id, strokes = std::move(strokes), fp = std::move(fp), target] {
#if INKHORN_WITH_PDFIUM
        impl_->saveDoc(id, strokes, fp, target);
#else
    (void)strokes;(void)fp;(void)target;impl_->failure(id,"PDF support is disabled.");
#endif
    });
}
void PdfEngine::exportClean(uint64_t id, const std::filesystem::path &target) {
    impl_->post(2, id, [this, id, target] {
        auto result = std::make_shared<Result>();
        result->document = id;
        result->type = Result::Type::OutputError;
#if INKHORN_WITH_PDFIUM
        try {
            impl_->saveDoc(id, {}, {}, target, true);
            result->path = target;
            result->type = Result::Type::Exported;
        } catch (const std::exception &e) {
            result->error = widen(e.what());
        }
#endif
        impl_->callback(result);
    });
}
void PdfEngine::print(uint64_t id, std::vector<Stroke> strokes, PrintRequest request) {
    impl_->post(7, id, [this, id, strokes = std::move(strokes), request = std::move(request)] {
        auto result = std::make_shared<Result>();
        result->document = id;
        result->type = Result::Type::OutputError;
#if INKHORN_WITH_PDFIUM
        try {
            impl_->printDoc(id, strokes, request);
            result->type = Result::Type::Printed;
        } catch (const std::exception &e) {
            result->error = widen(e.what());
        }
#endif
        impl_->callback(result);
    });
}
void PdfEngine::close(uint64_t id) {
    impl_->post(3, id, [this, id] {
#if INKHORN_WITH_PDFIUM
        auto i = impl_->docs.find(id);
        if (i != impl_->docs.end()) {
            if (i->second.handle)
                impl_->api.FPDF_CloseDocument(i->second.handle);
            impl_->docs.erase(i);
        }
#else
    (void)id;
#endif
    });
}
} // namespace pb
