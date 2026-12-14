#include "app.hpp"
#include "app_paths.hpp"
#include "core.hpp"
#include "display_diagnostics.hpp"
#include "document_dialogs.hpp"
#include "input_diagnostics.hpp"
#include "ink_tiles.hpp"
#include "interaction.hpp"
#include "pdf_engine.hpp"
#include "pen_input.hpp"
#include "runtime_trace.hpp"
#include "reader_navigation.hpp"
#include "shortcuts.hpp"
#include "storage.hpp"
#include "ui.hpp"
#include "window_routing.hpp"
#include <array>
#include <commctrl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <fstream>
#include <iomanip>
#include <optional>
#include <set>
#include <shellapi.h>
#include <span>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <windowsx.h>
#include <wrl/client.h>
#include <wincodec.h>

namespace pb {
using Microsoft::WRL::ComPtr;
constexpr UINT resultMessage = WM_APP + 12;
constexpr UINT openDocumentsMessage = WM_APP + 13, cleanupWindowsMessage = WM_APP + 14;
constexpr UINT mergeWindowsMessage = WM_APP + 15;
constexpr int pageId = 101, zoomId = 102, searchId = 103;
struct CachedPage {
    Bitmap cpu;
    ComPtr<ID2D1Bitmap> gpu;
};
struct Session {
    uint64_t id{};
    std::filesystem::path path;
    std::vector<Size> pages;
    History history;
    double scale{1}, scroll{}, horizontal{};
    bool fit{true}, hidden{}, saving{}, loading{true}, closing{}, preserveRecovery{}, fromRecent{};
    int page{}, pending{-1};
    uint64_t pendingTicket{};
    std::map<int, CachedPage> cache, thumbnails;
    ReaderNavigation reader;
    bool whole{}, spread{}, printAllowed{}, outputBusy{};
    int rotation{};
    int columns() const { return spread ? 2 : 1; }
    int rowStart(int i) const { return i / columns() * columns(); }
    Size shown(int i) const { return turnedSize(pages[i], rotation); }
    Size rowSize(int i) const {
        i = rowStart(i);
        Size row = shown(i);
        if (spread && i + 1 < int(pages.size())) {
            auto next = shown(i + 1);
            row.w += next.w;
            row.h = std::max(row.h, next.h);
        }
        return row;
    }
    double gap(int i) const { return spread && rowStart(i) + 1 < int(pages.size()) ? 14. : 0.; }
    double rowWidth(int i) const { return rowSize(i).w * scale + gap(i); }
    int selectionEnd{-1};
    Point selectionTip{};
    bool selects(int i) const {
        return selectionPage >= 0 && i >= std::min(selectionPage, selectionEnd) &&
               i <= std::max(selectionPage, selectionEnd);
    }
    mutable std::vector<double> pageOffsets;
    std::map<int, std::shared_ptr<PageText>> textCache;
    std::set<int> textErrors;
    int pendingText{-1}, searchPage{}, searchIndex{-1}, searchSkipped{};
    uint64_t textTicket{};
    bool pendingSearch{}, searchLimited{};
    std::wstring query;
    std::vector<TextMatch> matches;
    int selectionPage{-1}, selectionFirst{-1}, selectionLast{-1};
    int64_t sourceStamp{};
    uintmax_t sourceSize{};
};
struct App {
    static inline HWND broker{};
    static inline App *lastActive{};
    static inline std::vector<App *> windows;
    static inline std::vector<std::unique_ptr<App>> detached;
    static inline std::shared_ptr<PdfEngine> sharedEngine;
    static inline std::shared_ptr<Storage> sharedStorage;
    static inline std::shared_ptr<RuntimeMonitor> sharedMonitor;
    static inline size_t pendingOpenRequests{};
    static inline std::vector<std::unique_ptr<std::vector<std::filesystem::path>>> deferredOpens;
    HINSTANCE instance{};
    HWND window{}, pageEdit{}, zoomEdit{}, searchEdit{}, panel{};
    bool searchVisible{};
    bool minimized{};
    static inline uint64_t nextTextTicket{1};
    HFONT font{};
    UINT fontDpi{};
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> textFactory;
    ComPtr<IDWriteTextFormat> format, smallFormat;
    ComPtr<IDWriteTextFormat> homeTitle;
    ComPtr<ID2D1HwndRenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1StrokeStyle> roundStyle;
    ComPtr<ID2D1BitmapRenderTarget> inkTarget;
    ComPtr<ID2D1SolidColorBrush> inkBrush;
    ComPtr<ID2D1BitmapRenderTarget> liveTarget;
    ComPtr<ID2D1SolidColorBrush> liveBrush;
    struct InkKey {
        uint64_t document{}, revision{}, erasing{}, moving{};
        double scale{}, scroll{}, horizontal{}, width{}, height{}, dpi{}, header{}, paperLeft{}, paperRight{};
        bool operator==(const InkKey &) const = default;
    } inkKey{}, liveKey{};
    bool inkValid{}, liveValid{};
    uint64_t liveStroke{}, eraseRevision{};
    size_t livePoints{};
    Bounds liveBounds{};
    size_t geometryPointsBuilt{}, inkRebuilds{}, liveBoundsPointsVisited{};
    double lastPaintMilliseconds{};
    double nextInkPresent{};
    size_t paints{};
    D2D1_SIZE_U inkPixels{};
    bool inkUnavailable{};
    ToolIcons icons;
    RangeCursor rangeCursor;
    InputDiagnostics diagnostics;
    SCROLLINFO horizontalScrollInfo{};
    AxisLockedPan contactPanAxis, driverPanAxis;
    bool preciseContactPan{}, verticalContactPan{}, driverPanActive{}, navigationPenMessage{}, navigationTouchpadMessage{};
    double lastPenInput{-1e12};
    Point precisePanPoint{};
    std::optional<double> driverHorizontalTarget;
    bool penTemporaryEraser{}, mouseContact{}, penPositionKnown{};
    POINT penScreen{};
    PenContact penContact;
    PenCoordinates penCoordinates;
    InputToolMode inputToolMode;
    size_t fieldTextWrites{};
    ComPtr<ID2D1DCRenderTarget> popupTarget;
    ComPtr<ID2D1SolidColorBrush> popupBrush;
    HDC popupDC{};
    HBITMAP popupBitmap{};
    HGDIOBJ popupOldBitmap{};
    HBRUSH fieldBackground{};
    HWND tooltips{};
    std::array<std::wstring, 10> tooltipLabels;
    bool railHover{}, sidebarMoved{};
    double railUntil{}, railGrab{}, sidebarStart{};
    double lastScroll{};
    uint64_t railDocument{};
    int sidebarHover{-1};
    Point selectionMouse{};
    bool popupDragging{}, toolbarDraggable{}, toolbarMoved{};
    enum class PanelKind { Tool, Functions, Files, Color, Settings } panelKind{PanelKind::Tool};
    Shortcuts shortcuts;
    int settingsTab{}, recordingShortcut{-1};
    std::wstring settingsFeedback;
    UINT settingsTouch{};
    double settingsTouchY{}, settingsTouchScroll{};
    int settingsTouchRow{-1};
    bool settingsTouchMoved{};
    struct MenuRow {
        int command{};
        std::wstring label, detail;
        bool enabled{true}, checked{}, heading{};
    };
    std::vector<MenuRow> menuRows;
    double menuScroll{};
    int menuHover{-1}, menuFocus{-1};
    int mergeInsert{-1}, pendingMergeInsert{-1};
    int fileDragCommand{};
    UINT fileDragPointer{};
    POINT fileDragStart{};
    bool fileDragMoved{}, windowMoving{}, windowResizing{};
    bool titlePressed{}, titleWasFilesOpen{};
    POINT titlePressStart{};
    HWND mergeSource{}, mergeTarget{};
    ULONGLONG mergeHoverStart{};
    SIZE moveSize{};
    RECT moveStart{};
    bool mergePreview{}, moveCancelled{};
    LONG_PTR moveExStyle{};
    COLORREF moveColorKey{};
    BYTE moveAlpha{255};
    DWORD moveLayerFlags{};
    POINT dragProbePoint{};
    bool dragProbeKnown{};
    static constexpr UINT_PTR windowDragTimer = 5;
    static void CALLBACK windowDragTick(HWND h, UINT, UINT_PTR id, DWORD) {
        if (id == 4)
            KillTimer(h, id);
        auto *a = findWindow(h);
        if (!a || !a->windowMoving || a->windowResizing || a->moveCancelled) {
            KillTimer(h, id);
            return;
        }
        POINT screen{};
        if (!GetCursorPos(&screen))
            return;
        if (id == windowDragTimer && a->dragProbeKnown &&
            screen.x == a->dragProbePoint.x && screen.y == a->dragProbePoint.y)
            return;
        a->dragProbePoint = screen;
        a->dragProbeKnown = true;
        a->updateMergeTarget(screen);
    }
    int customColorIndex{7}, colorDrag{};
    Hsv draftColor;
    std::wstring draftHex;
    bool hexFocused{}, hexSelected{};
    std::vector<std::filesystem::path> recent;
    double toolbarAnchorX{1}, toolbarAnchorY{.5}, toolbarGrabX{}, toolbarGrabY{};
    int hoverControl{-1};
    UINT activePointer{};
    ScrollMomentum momentum, horizontalMomentum;
    WheelScroll wheel, horizontalWheel;
    bool spacePanHeld{}, middlePan{}, altWheelZoomed{};
    ULONGLONG pinchDistance{};
    DWORD pinchInstance{};
    InkStabilizer stabilizer;
    struct StrokeGeometry {
        std::vector<ComPtr<ID2D1PathGeometry>> chunks;
        std::vector<Bounds> boxes;
        ComPtr<ID2D1PathGeometry> tail;
        Bounds tailBox;
        size_t points{};
    };
    std::unordered_map<uint64_t, StrokeGeometry> shapes;
    InkTiles inkTiles;
    std::shared_ptr<RuntimeMonitor> runtimeMonitor;
    std::shared_ptr<PdfEngine> engine;
    std::shared_ptr<Storage> storage;
    std::vector<Session> sessions;
    int active{-1}, tool{};
    static inline uint64_t nextDocument{1};
    static inline uint64_t nextStroke{uint64_t(GetTickCount64()) << 16};
    static inline uint64_t nextRenderTicket{1};
    std::array<Color, 8> palette{{{25, 25, 28, 255},
                                  {21, 101, 192, 255},
                                  {211, 47, 47, 255},
                                  {46, 125, 50, 255},
                                  {239, 108, 0, 255},
                                  {123, 31, 162, 255},
                                  {110, 110, 120, 255},
                                  {255, 235, 59, 255}}};
    std::array<Color, 6> colors{{{0, 0, 0, 255},
                                 {21, 101, 192, 255},
                                 {211, 47, 47, 255},
                                 {0, 0, 0, 255},
                                 {255, 235, 59, 72},
                                 {21, 101, 192, 255}}};
    static constexpr double eraserWidth = 4;
    std::array<double, 6> widths{{1.5, 1.5, 1.5, eraserWidth, 12, 1.5}};
    Kind shapeKind{Kind::Rectangle};
    enum class Gesture { None, Draw, Pan, Erase, Move, Toolbar, Text, Rail, Sidebar, Link } gesture{Gesture::None};
    Stroke workingStroke;
    std::vector<Stroke> erased;
    std::optional<uint64_t> selected;
    Point startPoint{}, lastScreen{};
    double startScroll{}, startHorizontal{}, panelScroll{};
    int gesturePage{-1};
    bool penNear{}, fullscreen{}, showHeader{true}, dark{}, leftHand{}, fitGuard{}, quitting{}, smoke{};
    WINDOWPLACEMENT placement{};
    std::wstring notice;
    std::wstring toast;
    bool toastWarning{};
    double toastUntil{};
    static LRESULT CALLBACK brokerProc(HWND h, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_COPYDATA) {
            if (windows.empty())
                return 0;
            auto paths = readOpenPayload(reinterpret_cast<const COPYDATASTRUCT *>(l));
            if (!paths)
                return 0;
            auto request = std::make_unique<std::vector<std::filesystem::path>>(std::move(*paths));
            if (!PostMessageW(h, openDocumentsMessage, 0, reinterpret_cast<LPARAM>(request.get())))
                return 0;
            request.release();
            ++pendingOpenRequests;
            return 1;
        }
        if (message == openDocumentsMessage) {
            std::unique_ptr<std::vector<std::filesystem::path>> paths(
                reinterpret_cast<std::vector<std::filesystem::path> *>(l));
            const auto available = [](App *a) { return a && a->window && !a->closePrompt && !a->quitting; };
            auto *a = available(lastActive) ? lastActive : nullptr;
            if (!a)
                for (auto *candidate : windows)
                    if (available(candidate)) { a = candidate; break; }
            if (!a && !windows.empty()) {
                deferredOpens.push_back(std::move(paths));
                SetTimer(h, 1, 100, nullptr);
                return 0;
            }
            --pendingOpenRequests;
            if (a) {
                lastActive = a;
                for (const auto &path : *paths)
                    a->open(path);
                auto *focus = lastActive ? lastActive : a;
                if (IsIconic(focus->window))
                    ShowWindow(focus->window, SW_RESTORE);
                SetForegroundWindow(focus->window);
            }
            return 0;
        }
        if (message == WM_TIMER && w == 1) {
            KillTimer(h, 1);
            auto requests = std::move(deferredOpens);
            deferredOpens.clear();
            for (auto &request : requests)
                if (PostMessageW(h, openDocumentsMessage, 0, reinterpret_cast<LPARAM>(request.get())))
                    request.release();
                else
                    --pendingOpenRequests;
            return 0;
        }
        if (message == resultMessage) {
            std::unique_ptr<std::shared_ptr<Result>> result(reinterpret_cast<std::shared_ptr<Result> *>(l));
            for (auto *a : windows) {
                if ((!(*result)->document && a == windows.front()) ||
                    std::any_of(a->sessions.begin(), a->sessions.end(),
                                [&](const Session &s) { return s.id == (*result)->document; })) {
                    a->result(std::move(*result));
                    break;
                }
            }
            return 0;
        }
        if (message == cleanupWindowsMessage) {
            std::erase_if(detached, [](const auto &a) { return !a->window; });
            return 0;
        }
        if (message == mergeWindowsMessage) {
            auto *destination = findWindow(reinterpret_cast<HWND>(w));
            auto *source = findWindow(reinterpret_cast<HWND>(l));
            if (destination && source)
                destination->mergeWindow(*source, std::exchange(source->pendingMergeInsert, -1));
            return 0;
        }
        return DefWindowProcW(h, message, w, l);
    }
    static App *findWindow(HWND h) {
        for (auto *a : windows)
            if (h && a->window == h)
                return a;
        return nullptr;
    }
    bool canTransfer() const {
        return window && !closePrompt && !quitting && !titlePressed && gesture == Gesture::None && !activePointer &&
               !mouseContact && !penContact.active() &&
               std::none_of(sessions.begin(), sessions.end(), [](const Session &s) {
                   return s.loading || s.saving || s.outputBusy || s.closing;
               });
    }
    void prepareTransfer(Session &session) {
        cancelPreview(session);
        session.reader.linkTicket = 0;
        session.thumbnails.clear();
        engine->cancelRender(session.id);
        engine->cancelText(session.id);
        session.pending = session.pendingText = -1;
        session.pendingTicket = session.textTicket = 0;
        session.query.clear();
        session.matches.clear();
        // GPU resources belong to this window; CPU pages, history and text move intact.
        for (auto &[page, cached] : session.cache) {
            (void)page;
            cached.gpu.Reset();
        }
        inkTiles.forget(session.id);
    }
    bool mergeWindow(App &source, int insert = -1) {
        if (&source == this || source.sessions.empty() || !canTransfer() || !source.canTransfer()) {
            closePanel();
            showToast(L"请等待文档打开、保存或当前操作完成后再合并");
            return false;
        }
        // Reserve before changing either owner. Never save/reopen a PDF to move it.
        const auto previousSize = sessions.size();
        const auto position = insert < 0 ? previousSize : std::min(size_t(insert), previousSize);
        sessions.reserve(previousSize + source.sessions.size());
        closePanel();
        closeSearch();
        stopInertia();
        rememberView();
        source.closePanel();
        source.closeSearch();
        source.stopInertia();
        source.rememberView();
        const int incomingActive = int(position) + std::max(0, source.active);
        for (auto &session : source.sessions) {
            source.prepareTransfer(session);
            sessions.push_back(std::move(session));
        }
        // Move the incoming block into the indicated gap, preserving order within both windows.
        std::rotate(sessions.begin() + position, sessions.begin() + previousSize, sessions.end());
        source.sessions.clear();
        source.active = -1;
        active = incomingActive;
        selected.reset();
        shapes.clear();
        inkValid = liveValid = false;
        source.clearMergeTarget();
        DestroyWindow(source.window);
        lastActive = this;
        layout();
        if (!smoke) {
            ShowWindow(window, SW_SHOW);
            SetForegroundWindow(window);
        }
        return true;
    }
    bool fileAreaContains(POINT screen) const {
        if (!window || !header())
            return false;
        ScreenToClient(window, &screen);
        const double x = screen.x / dpi(), y = screen.y / dpi();
        return x >= fileLeft() && x <= fileEdge() && y >= 0 && y < header();
    }
    bool mergeListContains(POINT screen) const {
        if (!panel || panelKind != PanelKind::Files)
            return false;
        RECT box{};
        GetWindowRect(panel, &box);
        return PtInRect(&box, screen) != FALSE;
    }
    void setMergePreview(bool enabled) {
        if (mergePreview == enabled)
            return;
        mergePreview = enabled;
        if (enabled) {
            moveExStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
            moveLayerFlags = 0;
            moveAlpha = 255;
            if (moveExStyle & WS_EX_LAYERED)
                GetLayeredWindowAttributes(window, &moveColorKey, &moveAlpha, &moveLayerFlags);
            SetWindowLongPtrW(window, GWL_EXSTYLE, moveExStyle | WS_EX_LAYERED);
            SetLayeredWindowAttributes(window, 0, 190, LWA_ALPHA);
            if (moveSize.cx && moveSize.cy)
                SetWindowPos(window, nullptr, 0, 0, LONG(moveSize.cx * .94), LONG(moveSize.cy * .94),
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            if (moveExStyle & WS_EX_LAYERED)
                SetLayeredWindowAttributes(window, moveColorKey, moveAlpha, moveLayerFlags);
            else
                SetWindowLongPtrW(window, GWL_EXSTYLE, moveExStyle);
            // Remove temporary shrink at the current drop location, without moving the window.
            if (moveSize.cx && moveSize.cy)
                SetWindowPos(window, nullptr, 0, 0, moveSize.cx, moveSize.cy,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    void clearMergeTarget() {
        KillTimer(window, 4);
        if (auto *destination = findWindow(mergeTarget); destination && destination->mergeSource == window) {
            destination->closePanel();
        }
        mergeTarget = nullptr;
        mergeHoverStart = 0;
        setMergePreview(false);
    }
    void beginMergeHover(App &destination, ULONGLONG now) {
        clearMergeTarget();
        mergeTarget = destination.window;
        mergeHoverStart = now;
        destination.closePanel();
        destination.mergeSource = window;
        destination.invalidate();
        setMergePreview(true);
        SetTimer(window, 4, 300, windowDragTick);
    }
    App *findMergeTargetAt(POINT screen) const {
        const bool nearTitle = std::any_of(windows.begin(), windows.end(), [&](const App *candidate) {
            return candidate != this && IsWindowVisible(candidate->window) && !IsIconic(candidate->window) &&
                   candidate->fileAreaContains(screen);
        });
        if (!nearTitle)
            return nullptr;
        for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
            if (h == window || GetAncestor(h, GA_ROOTOWNER) == window || !IsWindowVisible(h) || IsIconic(h))
                continue;
            // Native dragging and desktop utilities can place transparent/cloaked surfaces above a title.
            const auto exStyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
            DWORD cloaked{};
            if ((exStyle & WS_EX_TRANSPARENT) ||
                (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked))
                continue;
            RECT box{};
            GetWindowRect(h, &box);
            if (!PtInRect(&box, screen))
                continue;
            // A taskbar/overlay can have a large bounding box but a tiny or nonrectangular region.
            // In particular an auto-hidden primary taskbar may extend across a display boundary.
            RECT regionBox{};
            const int regionKind = GetWindowRgnBox(h, &regionBox);
            const POINT local{screen.x - box.left, screen.y - box.top};
            if (regionKind == NULLREGION || (regionKind != ERROR && !PtInRect(&regionBox, local)))
                continue;
            if (regionKind == COMPLEXREGION) {
                if (HRGN region = CreateRectRgn(0, 0, 0, 0)) {
                    const bool outside = GetWindowRgn(h, region) != ERROR && !PtInRegion(region, local.x, local.y);
                    DeleteObject(region);
                    if (outside)
                        continue;
                }
            }
            if (exStyle & WS_EX_LAYERED) {
                BYTE alpha{};
                COLORREF key{};
                DWORD flags{};
                if (GetLayeredWindowAttributes(h, &key, &alpha, &flags) && (flags & LWA_ALPHA) && !alpha)
                    continue;
            }
            auto *candidate = findWindow(h);
            return candidate && candidate != this && candidate->canTransfer() && candidate->fileAreaContains(screen)
                       ? candidate : nullptr;
        }
        return nullptr;
    }
    void updateMergeTarget(POINT screen, ULONGLONG now = GetTickCount64()) {
        if (sessions.empty() || !canTransfer()) {
            clearMergeTarget();
            return;
        }
        App *destination = findWindow(mergeTarget);
        const bool inPanel = destination && destination->mergeListContains(screen);
        if (!destination || destination->mergeSource != window || !destination->canTransfer() ||
            (!inPanel && !destination->fileAreaContains(screen))) {
            clearMergeTarget();
            destination = findMergeTargetAt(screen);
            if (destination)
                beginMergeHover(*destination, now);
        }
        if (destination && !destination->panel && now - mergeHoverStart >= 300) {
            KillTimer(window, 4);
            destination->openPopup(PanelKind::Files, window);
            if (destination->panel)
                // Keep the moving window above the destination; only the independent menu is topmost.
                SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (destination && destination->panel) {
            ScreenToClient(destination->panel, &screen);
            const int position = screen.x >= 0 && screen.x < destination->popupWidth() * destination->dpi() &&
                                 screen.y >= 0 && screen.y < destination->popupHeight() * destination->dpi()
                                     ? destination->mergeInsertionAt(screen.y / destination->dpi())
                                     : int(destination->sessions.size());
            if (destination->mergeInsert != position || destination->menuHover != -1) {
                destination->mergeInsert = position;
                destination->menuHover = -1;
                InvalidateRect(destination->panel, nullptr, FALSE);
            }
        }
    }
    void endWindowMove(POINT screen, bool cancelled) {
        KillTimer(window, windowDragTimer);
        // Account for the final pointer position even if Windows coalesced the last move event.
        if (!cancelled && mergeTarget)
            updateMergeTarget(screen);
        auto *destination = findWindow(mergeTarget);
        const bool merge = !cancelled && destination && destination->mergeSource == window &&
                           destination->canTransfer() && destination->mergeListContains(screen);
        const HWND destinationWindow = destination ? destination->window : nullptr;
        pendingMergeInsert = merge ? destination->mergeInsert : -1;
        clearMergeTarget();
        windowMoving = windowResizing = false;
        layout();
        if (merge)
            // The broker transfers ownership after the native move loop has returned.
            PostMessageW(broker, mergeWindowsMessage, reinterpret_cast<WPARAM>(destinationWindow),
                         reinterpret_cast<LPARAM>(window));
    }
    App *detachDocument(int index, const POINT *drop = nullptr) {
        if (index < 0 || index >= int(sessions.size()) || closePrompt)
            return nullptr;
        auto &session = sessions[index];
        if (session.loading || session.saving || session.outputBusy || session.closing) {
            showToast(L"请等待文档打开或保存完成后再拆分");
            return nullptr;
        }
        finishGesture();
        stopInertia();
        closePanel();
        closeSearch();
        rememberView();
        auto child = std::make_unique<App>();
        child->instance = instance;
        child->smoke = smoke;
        child->factory = factory;
        child->textFactory = textFactory;
        child->format = format;
        child->smallFormat = smallFormat;
        child->homeTitle = homeTitle;
        child->roundStyle = roundStyle;
        auto *out = child.get();
        RECT bounds{};
        GetWindowRect(window, &bounds);
        if (fullscreen || IsZoomed(window)) {
            const LONG w = LONG((bounds.right - bounds.left) * .6);
            const LONG h = LONG((bounds.bottom - bounds.top) * .6);
            bounds.right = bounds.left + w;
            bounds.bottom = bounds.top + h;
        }
        const LONG w = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        POINT origin{bounds.left + 32, bounds.top + 32};
        if (drop) {
            origin = {drop->x - w / 4, drop->y - LONG(20 * dpi())};
        }
        auto h = CreateWindowExW(0, L"InkHornWindow", L"InkHorn", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                 origin.x, origin.y, w, height, nullptr, nullptr, instance, out);
        if (!h)
            return nullptr;
        if (drop) {
            RECT actual{};
            GetWindowRect(h, &actual);
            SetWindowPos(h, nullptr, drop->x - (actual.right - actual.left) / 4,
                         drop->y - LONG(out->header() * out->dpi() / 2), 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        out->palette = palette;
        out->colors = colors;
        out->widths = widths;
        out->shapeKind = shapeKind;
        out->leftHand = leftHand;
        out->dark = dark;
        out->toolbarDraggable = toolbarDraggable;
        out->shortcuts = shortcuts;
        out->recent = recent;
        prepareTransfer(session);
        out->sessions.push_back(std::move(session));
        out->active = 0;
        sessions.erase(sessions.begin() + index);
        if (active == index)
            active = sessions.empty() ? -1 : std::min(index, int(sessions.size() - 1));
        else if (active > index)
            --active;
        selected.reset();
        shapes.clear();
        inkValid = liveValid = false;
        detached.push_back(std::move(child));
        MARGINS margins{0, 0, 0, 1};
        DwmExtendFrameIntoClientArea(h, &margins);
        SetWindowPos(h, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        ShowWindow(h, smoke ? SW_HIDE : SW_SHOW);
        layout();
        out->layout();
        if (!smoke)
            SetForegroundWindow(h);
        return out;
    }
    void showToast(const std::wstring &message, bool warning = false) {
        toast = message;
        toastWarning = warning;
        toastUntil = inputTime() + 3;
        invalidate();
    }
    void expireToast(double now) {
        if (!toast.empty() && now >= toastUntil) {
            toast.clear();
            invalidate();
        }
    }
    std::filesystem::path diagnosticDirectory() const {
        return portableDataDirectory() / L"diagnostics";
    }
    void toggleDiagnostics() {
        if (diagnostics.active()) {
            diagnostics.stop();
            showToast(L"输入诊断已结束，日志已保存");
        } else {
            const auto directory = diagnosticDirectory();
            if (!directory.empty() && diagnostics.start(directory)) {
                diagnostics.navigation(driverPanActive, "start", driverPanAxis.axis());
                diagnostics.scrollRange(horizontalScrollInfo);
                showToast(L"输入诊断已开启，请测试侧键");
            } else
                showToast(L"无法创建输入诊断日志");
        }
    }
    void openDiagnosticDirectory() {
        const auto directory = diagnosticDirectory();
        std::error_code ec;
        if (directory.empty() || !std::filesystem::is_directory(directory, ec)) {
            showToast(L"请先开启一次笔输入诊断");
            return;
        }
        ShellExecuteW(window, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    uint64_t closePrompt{};
    int closePromptFocus{2}, closePromptHover{-1};
    D2D1_RECT_F closeCard() const {
        const float x = float((width() - 500) / 2), y = float((height() - 224) / 2);
        return D2D1::RectF(x, y, x + 500, y + 224);
    }
    D2D1_RECT_F closeButton(int index) const {
        const auto card = closeCard();
        const float x = card.left + 24 + index * 152;
        return D2D1::RectF(x, card.bottom - 66, x + 140, card.bottom - 24);
    }
    int closeButtonHit(double x, double y) const {
        for (int i = 0; i < 3; ++i) {
            auto r = closeButton(i);
            if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom)
                return i;
        }
        return -1;
    }
    void showClosePrompt(uint64_t id) {
        closePanel();
        closeSearch();
        stopInertia();
        closePrompt = id;
        closePromptFocus = 2;
        closePromptHover = -1;
        if (tooltips)
            SendMessageW(tooltips, TTM_POP, 0, 0);
        ShowWindow(pageEdit, SW_HIDE);
        ShowWindow(zoomEdit, SW_HIDE);
        SetFocus(window);
        invalidate();
    }
    void answerClosePrompt(int answer) {
        const uint64_t id = closePrompt;
        closePrompt = 0;
        auto found =
            std::find_if(sessions.begin(), sessions.end(), [&](const Session &s) { return s.id == id; });
        if (found == sessions.end()) {
            quitting = false;
            layout();
            return;
        }
        const int index = int(found - sessions.begin());
        if (answer == 0) {
            quitting = false;
            layout();
            return;
        }
        if (answer == 1) {
            closeDocument(index, true);
            if (quitting)
                closeWindow();
        } else {
            found->closing = true;
            layout();
            save();
        }
        invalidate();
    }
    void paintClosePrompt() {
        if (!closePrompt)
            return;
        rect(D2D1::RectF(0, 0, float(width()), float(height())), {33, 43, 62, 75});
        const auto card = closeCard();
        for (int spread = 7; spread >= 1; --spread)
            rect(D2D1::RectF(card.left - spread, card.top - spread + 4, card.right + spread,
                             card.bottom + spread + 4),
                 {20, 30, 50, 5}, 24.f + spread);
        rect(card, {255, 255, 255, 255}, 24);
        text(L"保存笔记后关闭？", D2D1::RectF(card.left + 26, card.top + 25, card.right - 26, card.top + 54),
             {49, 60, 80, 255});
        auto s = std::find_if(sessions.begin(), sessions.end(),
                              [&](const Session &item) { return item.id == closePrompt; });
        text(s == sessions.end() ? L"当前文档" : s->path.filename().wstring(),
             D2D1::RectF(card.left + 26, card.top + 64, card.right - 26, card.top + 90), {91, 110, 145, 255});
        text(L"保存后关闭文件；选择“不保存”将放弃本次未保存的修改。",
             D2D1::RectF(card.left + 26, card.top + 104, card.right - 22, card.top + 130),
             {122, 132, 150, 255}, true);
        const wchar_t *names[] = {L"取消", L"不保存", L"保存并关闭"};
        for (int i = 0; i < 3; ++i) {
            const auto button = closeButton(i);
            const bool hovered = i == closePromptHover;
            rect(button,
                 i == 2 ? (hovered ? Color{62, 107, 199, 255} : Color{73, 119, 213, 255})
                        : (hovered ? Color{231, 236, 245, 255} : Color{243, 246, 250, 255}),
                 13);
            if (i == closePromptFocus) {
                color(i == 2 ? Color{38, 83, 172, 255} : Color{156, 176, 212, 255});
                target->DrawRoundedRectangle(D2D1::RoundedRect(button, 13, 13), brush.Get(), 1.5f);
            }
            const float textWidth = i == 2 ? 70.f : (i == 1 ? 42.f : 28.f);
            const float x = (button.left + button.right - textWidth) / 2;
            text(names[i], D2D1::RectF(x, button.top + 11, button.right - 8, button.bottom - 5),
                 i == 2 ? Color{255, 255, 255, 255} : Color{86, 99, 122, 255});
        }
    }
    double dpi() const {
        return GetDpiForWindow(window) / 96.0;
    }
    Session *doc() {
        return active >= 0 && active < int(sessions.size()) ? &sessions[active] : nullptr;
    }
    const Session *doc() const {
        return active >= 0 && active < int(sessions.size()) ? &sessions[active] : nullptr;
    }
    double width() const {
        RECT r{};
        GetClientRect(window, &r);
        return (r.right - r.left) / dpi();
    }
    double height() const {
        RECT r{};
        GetClientRect(window, &r);
        return (r.bottom - r.top) / dpi();
    }
    double header() const {
        return !fullscreen || showHeader ? 40 : 0;
    }
    double bodyHeight() const {
        return height() - header();
    }
    double fileEdge() const {
        return std::min(284.0, navigation().left - 16.0);
    }
    double fileLeft() const {
        return doc() ? 90 : 50;
    }
    size_t homeRecentCount() const {
        const auto card = homeCard();
        return std::min(recent.size(), size_t(std::clamp(int((card.bottom - card.top - 70) / 58), 1, 5)));
    }
    D2D1_RECT_F homeCard() const {
        const double w = std::min(860.0, width() - 156);
        const double h = std::min(376.0, std::max(280.0, bodyHeight() - 64));
        return D2D1::RectF(float((width() - w) / 2), float(header() + (bodyHeight() - h) / 2),
                           float((width() + w) / 2), float(header() + (bodyHeight() + h) / 2));
    }
    D2D1_RECT_F homeLeft() const {
        auto card = homeCard();
        card.right = card.left + float(std::clamp((card.right - card.left) * .34, 168.0, 256.0));
        return card;
    }
    D2D1_RECT_F homeRight() const {
        auto card = homeCard();
        card.left = homeLeft().right + 48;
        return card;
    }
    D2D1_RECT_F homeOpenButton() const {
        const auto card = homeLeft();
        const float center = (card.left + card.right) / 2, y = (card.top + card.bottom) / 2 + 14;
        return D2D1::RectF(center - 84, y, center + 84, y + 44);
    }
    D2D1_RECT_F homeRecentRow(size_t index) const {
        const auto card = homeRight();
        const float top = (card.top + card.bottom - float(70 + homeRecentCount() * 58)) / 2;
        const float y = top + 70 + float(index * 58);
        return D2D1::RectF(card.left, y, card.right, y + 52);
    }
    int homeHit(double x, double y) const {
        auto inside = [&](D2D1_RECT_F r) {
            return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
        };
        if (inside(homeOpenButton()))
            return 30;
        for (size_t i = 0; i < homeRecentCount(); ++i)
            if (inside(homeRecentRow(i)))
                return 40 + int(i);
        return -1;
    }
    void rememberRecent(const std::filesystem::path &path) {
        if (smoke)
            return;
        auto key = [](const std::filesystem::path &p) {
            auto value = p.lexically_normal().wstring();
            std::transform(value.begin(), value.end(), value.begin(),
                           [](wchar_t c) { return wchar_t(towlower(c)); });
            return value;
        };
        const auto identity = key(path);
        std::erase_if(recent, [&](const auto &item) { return key(item) == identity; });
        recent.insert(recent.begin(), path);
        if (recent.size() > 20)
            recent.resize(20);
        if (storage)
            storage->writeRecent(recent);
        for (auto *other : windows)
            if (other != this)
                other->recent = recent;
    }
    void forgetRecent(const std::filesystem::path &path) {
        auto key = [](const std::filesystem::path &p) {
            auto value = p.lexically_normal().wstring();
            std::transform(value.begin(), value.end(), value.begin(),
                           [](wchar_t c) { return wchar_t(towlower(c)); });
            return value;
        };
        const auto identity = key(path);
        std::erase_if(recent, [&](const auto &item) { return key(item) == identity; });
        if (storage)
            storage->writeRecent(recent);
        for (auto *other : windows)
            if (other != this)
                other->recent = recent;
        hoverControl = -1;
        showToast(L"文件不存在", true);
    }
    static bool missingFile(const std::filesystem::path &path) {
        std::error_code ec;
        const auto status = std::filesystem::status(path, ec);
        return ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory ||
               (!ec && !std::filesystem::is_regular_file(status));
    }
    void openRecent(size_t index) {
        if (index >= recent.size())
            return;
        const auto path = recent[index];
        if (missingFile(path)) {
            forgetRecent(path);
            return;
        }
        open(path, true);
    }
    void centeredText(const std::wstring &value, D2D1_RECT_F box, Color c, bool title = false,
                      bool vertically = false) {
        auto *textFormat = title ? homeTitle.Get() : format.Get();
        const auto alignment = textFormat->GetTextAlignment();
        const auto paragraph = textFormat->GetParagraphAlignment();
        textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        if (vertically)
            textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        color(c);
        target->DrawTextW(value.c_str(), UINT32(value.size()), textFormat, box, brush.Get(),
                          D2D1_DRAW_TEXT_OPTIONS_CLIP);
        textFormat->SetTextAlignment(alignment);
        textFormat->SetParagraphAlignment(paragraph);
    }
    void paintHome() {
        const auto card = homeCard();
        const auto left = homeLeft(), right = homeRight();
        const float center = (left.left + left.right) / 2, cy = (card.top + card.bottom) / 2;
        icons.logo(target.Get(), D2D1::RectF(center - 38, cy - 108, center + 38, cy - 32));
        centeredText(L"InkHorn", D2D1::RectF(left.left, cy - 23, left.right, cy + 7), Theme::text, true);
        rect(D2D1::RectF(left.right + 23, cy - 96, left.right + 24, cy + 96), {225, 230, 240, 255}, .5f);
        if (recent.empty()) {
            text(L"开始阅读与书写", D2D1::RectF(right.left, cy - 70, right.right, cy - 38), Theme::text);
            text(L"点击左侧按钮打开 PDF", D2D1::RectF(right.left, cy - 22, right.right, cy + 4),
                 Theme::muted);
            text(L"也可以将 PDF 拖入窗口", D2D1::RectF(right.left, cy + 13, right.right, cy + 39),
                 Theme::muted);
            text(L"页面上书写，两侧空白处滑动", D2D1::RectF(right.left, cy + 52, right.right, cy + 78),
                 Theme::muted, true);
        } else {
            const float top = (right.top + right.bottom - float(70 + homeRecentCount() * 58)) / 2;
            text(L"最近打开", D2D1::RectF(right.left + 10, top + 20, right.right, top + 50), Theme::text);
            for (size_t i = 0; i < homeRecentCount(); ++i) {
                const auto row = homeRecentRow(i);
                rect(row, hoverControl == 40 + int(i) ? Color{231, 237, 247, 255} : Theme::surface, 14);
                rect(D2D1::RectF(row.left + 15, row.top + 14, row.left + 32, row.top + 37),
                     {232, 115, 126, 255}, 4);
                text(recent[i].filename().wstring(),
                     D2D1::RectF(row.left + 46, row.top + 8, row.right - 18, row.top + 29), Theme::text);
                text(recent[i].parent_path().wstring(),
                     D2D1::RectF(row.left + 46, row.top + 29, row.right - 18, row.bottom - 3), Theme::muted,
                     true);
            }
        }
        const auto button = homeOpenButton();
        if (hoverControl == 30)
            rect(button, Theme::accent, 22);
        else {
            color(Theme::accent);
            target->DrawRoundedRectangle(D2D1::RoundedRect(button, 22, 22), brush.Get(), 1.5f);
        }
        centeredText(L"打开 PDF", button, hoverControl == 30 ? Color{255, 255, 255, 255} : Theme::accent,
                     false, true);
    }
    D2D1_RECT_F navigation() const {
        const float x = float((width() - 236) / 2);
        return D2D1::RectF(x, 5, x + 236, 35);
    }
    void paintTransientUI() {
        if (!toast.empty() && inputTime() < toastUntil) {
            const float w = float(std::min(width() - 80, std::max(240.0, toast.size() * 14.0 + 36)));
            const float x = float((width() - w) / 2), y = float(header() + 14);
            rect(D2D1::RectF(x - 3, y + 2, x + w + 3, y + 38), {45, 61, 90, 18}, 16);
            const auto box = D2D1::RectF(x, y, x + w, y + 36);
            const Color tone = toastWarning ? Color{194, 133, 143, 255} : Theme::text;
            rect(box, toastWarning ? Color{255, 251, 252, 255} : Theme::surface, 14);
            if (toastWarning) {
                color(tone);
                target->DrawRoundedRectangle(D2D1::RoundedRect(box, 14, 14), brush.Get(), 1);
            }
            centeredText(toast, D2D1::RectF(x + 14, y, x + w - 14, y + 36), tone, false, true);
        }
        if (diagnostics.active()) {
            const float w = float(std::min(860.0, width() - 160)), x = float((width() - w) / 2);
            const float y = float(height() - 90);
            rect(D2D1::RectF(x, y, x + w, y + 58), {238, 243, 253, 245}, 14);
            text(L"笔输入诊断 · " + chordLabel(shortcuts.forCommand(17)) + L" 结束 · " +
                     chordLabel(shortcuts.forCommand(18)) + L" 日志目录",
                 D2D1::RectF(x + 16, y + 8, x + w - 16, y + 29), Theme::accent, true);
            text(diagnostics.last(), D2D1::RectF(x + 16, y + 31, x + w - 16, y + 53), Theme::text, true);
        }
    }
    double toolbarContentHeight() const {
        return toolbarDraggable ? 510 : 494;
    }
    int toolbarGlyph(int button) const {
        if (button == 9)
            return 14;
        if (button != 5)
            return button;
        switch (shapeKind) {
        case Kind::Ellipse:
            return 9;
        case Kind::Line:
            return 10;
        case Kind::Arrow:
            return 11;
        default:
            return 5;
        }
    }
    static bool configurableTool(int button) {
        return button > 0 && button < 6 && button != 3;
    }
    double toolsTop() const {
        return toolbarDraggable ? 24 : 8;
    }
    double sidebarWidth() const {
        const auto *s = doc();
        return s && !s->loading && s->reader.open ? std::clamp(width() * .22, 206., 288.) : 0.;
    }
    double paperLeft() const {
        return sidebarWidth() + (leftHand ? 116 : 32);
    }
    double paperRight() const {
        return width() - (leftHand ? 32 : 116);
    }
    D2D1_RECT_F toolbar() const {
        float w = 60, h = float(std::min(toolbarContentHeight(), std::max(140.0, bodyHeight() - 32)));
        float x = leftHand ? float(sidebarWidth() + 16) : float(width() - 84), y = float(header() + (bodyHeight() - h) / 2);
        if (toolbarMoved) {
            x = float(sidebarWidth() + 12 + toolbarAnchorX * std::max(0.0, width() - sidebarWidth() - w - 36));
            y = float(header() + 12 + toolbarAnchorY * std::max(0.0, bodyHeight() - h - 24));
        }
        return D2D1::RectF(x, y, x + w, y + h);
    }
    int toolHit(double x, double y) const {
        auto r = toolbar();
        if (x < r.left || x > r.right || y < r.top || y > r.bottom)
            return -1;
        double yy = y - r.top - toolsTop() + panelScroll;
        for (int i = 0; i < 10; ++i) {
            double top = i * 46 + (i >= 6 ? 12 : 0);
            if (yy >= top && yy < top + 42)
                return i;
        }
        return -2;
    }
    bool toolbarContains(double x, double y) const {
        auto r = toolbar();
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    }
    bool toolbarHandle(double x, double y) const {
        auto r = toolbar();
        return toolbarDraggable && toolbarContains(x, y) && y < r.top + 22;
    }
    D2D1::Matrix3x2F toolbarIconTransform() const {
        const auto bar = toolbar();
        return leftHand ? D2D1::Matrix3x2F(-1, 0, 0, 1, bar.left + bar.right, 0)
                        : D2D1::Matrix3x2F::Identity();
    }
    int cursorTool(double x, double y) {
        auto *s = doc();
        if (!s || s->loading || s->hidden || s->closing || closePrompt || y < header() ||
            toolbarContains(x, y) || gesture == Gesture::Pan || gesture == Gesture::Toolbar ||
            pageAt(x, y) < 0)
            return -1;
        const int effective = gesture == Gesture::Erase || (penNear && penTemporaryEraser) ? 3 : tool;
        return effective >= 1 && effective <= 4 ? effective : -1;
    }
    double cursorDiameter(int effective) {
        if (effective == 3)
            return eraserWidth;
        const double width =
            effective == 1 || effective == 2 ? pressureWidth(1, widths[effective], true) : widths[effective];
        return width * doc()->scale;
    }
    HCURSOR panCursor() const {
        return LoadCursorW(nullptr, verticalContactPan ? IDC_ARROW : IDC_SIZEALL);
    }
    void updateCursorAt(double x, double y) {
        if (smoke)
            return;
        const auto sb = searchBox();
        if (searchVisible && x >= sb.left && x <= sb.right && y >= sb.top && y <= sb.bottom) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        if (rail().contains(x, y) || gesture == Gesture::Rail || readerHit(x, y) >= 0 ||
            (x < sidebarWidth() && y >= header())) {
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return;
        }
        if (toolbarHandle(x, y) || gesture == Gesture::Toolbar) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return;
        }
        if (gesture == Gesture::Pan || (spacePanHeld && doc() && !doc()->loading &&
            y >= header() && !toolbarContains(x, y))) {
            SetCursor(gesture == Gesture::Pan ? panCursor() : LoadCursorW(nullptr, IDC_SIZEALL));
            return;
        }
        if (auto *s = doc(); s && tool == 0 && !closePrompt && y >= header() &&
            !toolbarContains(x, y) && !s->loading) {
            int page = pageAt(x, y);
            auto found = s->textCache.find(page);
            if (found != s->textCache.end() && found->second->hit(pagePoint(x, y, page)) >= 0) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return;
            }
        }
        const int effective = cursorTool(x, y);
        if (effective >= 0) {
            SetCursor(effective == 3 ? rangeCursor.eraser(dpi(), factory.Get(), icons)
                                     : rangeCursor.get(cursorDiameter(effective), dpi(), colors[effective]));
        } else
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    void refreshCursor() {
        POINT p{};
        if (penPositionKnown && (penNear || penContact.active()))
            p = penScreen;
        else if (!GetCursorPos(&p))
            return;
        ScreenToClient(window, &p);
        const double x = p.x / dpi(), y = p.y / dpi();
        if (x >= 0 && x < width() && y >= 0 && y < height())
            updateCursorAt(x, y);
    }
    void inputToolChanged() {
        selected.reset();
        if (auto *s = doc())
            s->selectionPage = -1;
        if (panel && (panelKind == PanelKind::Tool || panelKind == PanelKind::Color))
            closePanel();
        invalidate();
    }
    void usePenInput() {
        if (inputToolMode.pen(tool))
            inputToolChanged();
    }
    bool mouseInput(UINT message) {
        INPUT_MESSAGE_SOURCE source{};
        const bool known = GetCurrentInputMessageSource(&source) != FALSE;
        navigationPenMessage = known && source.deviceType == IMDT_PEN;
        navigationTouchpadMessage = known && source.deviceType == IMDT_TOUCHPAD;
        if (message == WM_MOUSEMOVE && (navigationTouchpadMessage ||
            (known && source.deviceType == IMDT_MOUSE && !promotedPointerMouse(GetMessageExtraInfo())))) {
            endDriverPan();
            lastPenInput = -1e12;
        }
        if (mouseContact && gesture == Gesture::Pan && message == WM_MOUSEMOVE &&
            (!promotedPointerMouse(GetMessageExtraInfo()) || (middlePan && known && source.deviceType == IMDT_PEN)))
            return true;
        const bool accepted = acceptMouseInput(message, GetMessageExtraInfo(), penContact.active(),
                                               inputToolMode.penActive(), known, source.deviceType);
        diagnostics.mouseSource(message, known, source, accepted);
        if (!accepted)
            return false;
        if (known && source.deviceType == IMDT_PEN && navigationMouseMessage(message))
            return true;
        if (spacePanHeld || middlePan || gesture == Gesture::Pan || navigationMouseMessage(message)) {
            penNear = penTemporaryEraser = penPositionKnown = false;
            return true; // View navigation must not replace a selected pen/shape with the pointer.
        }
        const bool changed = inputToolMode.mouse(tool);
        penNear = penTemporaryEraser = penPositionKnown = false;
        if (changed)
            inputToolChanged();
        return true;
    }
    void stopInertia() {
        momentum.stop();
        wheel.stop();
        horizontalMomentum.stop();
        horizontalWheel.stop();
        if (window)
            KillTimer(window, 2);
    }
    void endDriverPan() {
        driverPanActive = false;
        driverPanAxis.reset();
        driverHorizontalTarget.reset();
    }
    bool recentPenInput(double time = inputTime()) const {
        return time >= lastPenInput && time - lastPenInput < .25;
    }
    void driverPan(double dx, double dy, double time = inputTime()) {
        if (!doc() || doc()->loading || closePrompt || panel || gesture != Gesture::None) return;
        stopInertia();
        driverPanActive = true;
        const auto movement = driverPanAxis.step(dx, dy, time);
        doc()->horizontal += movement.x;
        doc()->scroll += movement.y;
        clampScroll();
        diagnostics.navigation(true, "driver-pan", driverPanAxis.axis());
        if (movement.x || movement.y) {
            rememberView();
            requestPage();
            invalidate();
        }
    }
    void beginPan(double x, double y, bool precise = false, bool verticalOnly = false) {
        stopInertia();
        endDriverPan();
        preciseContactPan = precise;
        verticalContactPan = verticalOnly;
        contactPanAxis.reset();
        precisePanPoint = {x, y, 0};
        if (closePrompt)
            return;
        auto *s = doc();
        if (!s || s->loading || s->closing)
            return;
        gesture = Gesture::Pan;
        lastScreen = {x, y, 0};
        startScroll = s->scroll;
        startHorizontal = s->horizontal;
        momentum.begin(s->scroll, inputTime());
        horizontalMomentum.begin(s->horizontal, inputTime());
    }
    void holdPan(bool held) {
        if (spacePanHeld == held) return;
        spacePanHeld = held;
        if (held && (penContact.active() || mouseContact) && gesture != Gesture::None &&
            gesture != Gesture::Pan && gesture != Gesture::Toolbar) {
            POINT position = penScreen;
            if (penContact.active() || GetCursorPos(&position)) {
                ScreenToClient(window, &position);
                finishGesture();
                beginPan(position.x / dpi(), position.y / dpi(), penContact.active());
            }
        }
        refreshCursor();
    }
    void middleDown(double x, double y, bool precise = false) {
        if (!doc() || doc()->loading || closePrompt || y < header() || x < sidebarWidth() || toolbarContains(x, y) || penContact.active())
            return;
        const auto search = searchBox();
        if (searchVisible && x >= search.left && x <= search.right && y >= search.top && y <= search.bottom)
            return;
        if (!smoke) SetFocus(window);
        closePanel();
        if (gesture != Gesture::None) finishGesture();
        beginPan(x, y, precise);
        if (gesture == Gesture::Pan) {
            mouseContact = middlePan = true;
            SetCapture(window);
            refreshCursor();
        }
    }
    bool scrolling() const {
        return momentum.active() || wheel.active() || horizontalMomentum.active() || horizontalWheel.active();
    }
    void animateScroll(double time = inputTime()) {
        auto *s = doc();
        if (!s || s->loading || gesture != Gesture::None || !scrolling()) {
            stopInertia();
            return;
        }
        const double delta = wheel.active() ? wheel.tick(time) : momentum.tick(time);
        const double horizontalDelta = horizontalWheel.active() ? horizontalWheel.tick(time) : horizontalMomentum.tick(time);
        const double previous = s->scroll;
        const double previousHorizontal = s->horizontal;
        s->scroll += delta;
        s->horizontal += horizontalDelta;
        clampScroll();
        if (std::abs(s->scroll - previous - delta) > .01) {
            momentum.stop();
            wheel.stop();
        }
        if (std::abs(s->horizontal - previousHorizontal - horizontalDelta) > .01) {
            horizontalMomentum.stop();
            horizontalWheel.stop();
        }
        if (!scrolling()) {
            KillTimer(window, 2);
            rememberView();
        }
        if (s->scroll != previous || s->horizontal != previousHorizontal) {
            requestPage();
            invalidate();
        }
    }
    DocumentRail rail() const {
        const double view = bodyHeight();
        return {width(), header() + 8, height() - 8, view,
                doc() && !doc()->loading ? std::max(0., totalHeight() - view + 20) : 0., doc() ? doc()->scroll : 0.};
    }
    void dragRail(double y) {
        doc()->scroll = rail().scrollAt(y, railGrab);
        clampScroll();
        requestPage();
        invalidate();
    }
    void paintRail() {
        bool activeRail = railHover || gesture == Gesture::Rail;
        if (!activeRail && inputTime() >= railUntil) return;
        auto r = rail();
        if (!r.enabled()) return;
        float x = float(r.left + 6), w = activeRail ? 4.f : 2.5f;
        if (activeRail)
            rect({x - 5, float(r.top), x + 5, float(r.bottom)}, {128, 144, 170, 36}, 5);
        rect({x - w, float(r.position), x + w, float(r.position + r.thumb)},
             gesture == Gesture::Rail ? Theme::accent : Color{121, 137, 163, 205}, w);
    }
    static ReadingPosition position(const Session &s, double top) {
        return {s.page, s.rotation, s.scale, (s.scroll - top) / s.scale, s.horizontal / s.scale,
                s.fit, s.whole, s.spread};
    }
    void recordJump() {
        auto &s = *doc();
        auto &nav = s.reader;
        if (nav.back.size() >= 128) nav.back.erase(nav.back.begin());
        nav.back.push_back(position(s, topOf(s.page)));
        nav.forward.clear();
    }
    void changeLayout(int rotation, bool spread) {
        auto &s = *doc();
        s.rotation = rotation;
        s.spread = spread;
        s.pageOffsets.clear();
        inkValid = liveValid = false;
        s.reader.linkTicket = 0;
    }
    void historyJump(bool forward) {
        auto *s = doc();
        if (!s || s->loading || gesture != Gesture::None) return;
        auto &source = forward ? s->reader.forward : s->reader.back;
        auto &dest = forward ? s->reader.back : s->reader.forward;
        if (source.empty()) return;
        dest.push_back(position(*s, topOf(s->page)));
        auto p = source.back();
        source.pop_back();
        changeLayout(p.rotation, p.spread);
        s->fit = p.fit;
        s->whole = p.whole;
        s->page = p.page;
        s->scale = p.scale;
        s->scroll = topOf(p.page) + p.offset * s->scale;
        s->horizontal = p.horizontal * s->scale;
        layout();
        rememberView();
    }
    void viewCommand(int command) {
        auto *s = doc();
        if (!s || s->loading) return;
        finishGesture();
        recordJump();
        int page = s->page;
        int turn = (s->rotation + (command == 41 ? 1 : command == 44 ? 3 : 0)) % 4;
        changeLayout(turn, command == 46 ? !s->spread : s->spread);
        if (command == 4 || command == 45 || command == 46) {
            s->fit = true;
            s->whole = command == 45 || (command == 46 && s->whole);
        }
        s->horizontal = 0;
        s->scroll = topOf(page) - 20;
        layout();
        rememberView();
    }
    void jump(Destination targetPage, bool bookmark = false, int markRotation = 0, bool centerNote = false) {
        auto &s = *doc();
        if (targetPage.page < 0 || targetPage.page >= int(s.pages.size())) return;
        stopInertia();
        endDriverPan();
        recordJump();
        s.reader.linkTicket = 0;
        if (bookmark && s.rotation != markRotation) changeLayout(markRotation, s.spread);
        s.page = targetPage.page;
        if (s.fit) fitScale(s);
        auto p = Point{targetPage.x, targetPage.y};
        if (!bookmark && (p.x || p.y)) p = turnedPoint(p, s.pages[s.page], s.rotation);
        s.scroll = topOf(s.page) + p.y * s.scale - (centerNote ? bodyHeight() * .28 : bookmark ? 0 : 20);
        double left = !bookmark && s.spread && s.page % 2 ? s.shown(s.page - 1).w * s.scale + 14 : 0;
        s.horizontal = std::clamp(left + p.x * s.scale - (centerNote ? (paperRight() - paperLeft()) * .2 : 0), 0.,
                                  std::max(0., s.rowWidth(s.page) - (paperRight() - paperLeft())));
        clampScroll();
        requestPage();
        updateFields();
        rememberView();
        invalidate();
    }
    double listTop() const {
        return header() + (doc()->reader.tab == ReaderTab::Bookmarks ? 96 : 54);
    }
    D2D1_RECT_F readerButton(int i) const {
        if (!i) return {48, 5, 82, 35};
        float center = float(sidebarWidth() * (i - .5) / 4), y = float(header());
        if (i == 5) return {12, y + 55, float(sidebarWidth() - 12), y + 89};
        return {center - 22, y + 8, center + 22, y + 44};
    }
    int readerHit(double x, double y) const {
        if (!doc() || doc()->loading) return -1;
        for (int i = 0; i <= 5; ++i) {
            if (i == 0 && !header()) continue;
            if (i && !sidebarWidth()) break;
            if (i == 5 && doc()->reader.tab != ReaderTab::Bookmarks) break;
            auto r = readerButton(i);
            if (x >= r.left && x < r.right && y >= r.top && y < r.bottom) return i;
        }
        return -1;
    }
    void readerTips() {
        static const wchar_t *tips[]{L"展开或收起侧边栏", L"章节列表", L"个人书签", L"页面缩略图", L"批注列表", L"添加当前位置"};
        for (int i = 0; i <= 5; ++i) {
            TOOLINFOW info{sizeof(info)};
            info.hwnd = window;
            info.uId = UINT_PTR(20 + i);
            bool exists = SendMessageW(tooltips, TTM_GETTOOLINFOW, 0, LPARAM(&info)) != 0;
            info.uFlags = TTF_SUBCLASS | TTF_TRANSPARENT;
            auto box = readerButton(i);
            info.rect = {};
            if (readerHit((box.left + box.right) / 2, (box.top + box.bottom) / 2) == i)
                info.rect = {LONG(box.left * dpi()), LONG(box.top * dpi()), LONG(box.right * dpi()), LONG(box.bottom * dpi())};
            info.lpszText = const_cast<wchar_t *>(tips[i]);
            SendMessageW(tooltips, exists ? TTM_NEWTOOLRECTW : TTM_ADDTOOLW, 0, LPARAM(&info));
        }
    }
    void paintReaderButton(int i) {
        auto &nav = doc()->reader;
        const auto box = readerButton(i);
        const bool activeTab = i ? i == int(nav.tab) + 1 : nav.open;
        if (!i || activeTab || hoverControl == 60 + i)
            rect(box, activeTab ? tintSurface(Theme::accent) :
                      hoverControl == 60 + i ? Color{230, 235, 245, 255} : Theme::inset, 10);
        readerGlyph(target.Get(), brush.Get(), roundStyle.Get(), ReaderGlyph(i), box,
                    activeTab ? Theme::accent : Theme::text);
    }
    void cancelPreview(Session &s) {
        if (s.reader.pendingThumbnail >= 0) engine->cancelThumbnail(s.id);
        s.reader.pendingThumbnail = -1;
        s.reader.thumbnailTicket = 0;
    }
    std::pair<int, int> visibleRows() {
        auto &s = *doc();
        auto &nav = s.reader;
        double viewport = std::max(0., height() - listTop() - 8);
        if (nav.tab == ReaderTab::Notes) nav.listNotes(s.history);
        nav.arrange(s.page, int(s.pages.size()), viewport);
        return {int(nav.offset() / nav.rowHeight()),
                std::min(nav.count(int(s.pages.size())), int(std::ceil((nav.offset() + viewport) / nav.rowHeight())))};
    }
    void requestThumbnail() {
        if (smoke || !sidebarWidth() || presentationPaused() || windowMoving || closePrompt) return;
        auto &s = *doc();
        auto &nav = s.reader;
        if (nav.tab != ReaderTab::Thumbnails) return;
        auto [first, end] = visibleRows();
        if (nav.pendingThumbnail >= 0) {
            if (nav.pendingThumbnail >= first && nav.pendingThumbnail < end) return;
            cancelPreview(s);
        }
        if (s.pending >= 0 || gesture != Gesture::None || penContact.active()) return;
        end = std::min(end, first + ReaderNavigation::thumbnailLimit);
        for (int i = first; i < end; ++i) {
            if (s.thumbnails.contains(i)) continue;
            nav.pendingThumbnail = i;
            nav.thumbnailTicket = nextRenderTicket++;
            engine->thumbnail(s.id, i, nav.thumbnailTicket);
            return;
        }
    }
    void editBookmark(int remove = -1) {
        auto &s = *doc();
        auto &nav = s.reader;
        if (remove >= 0)
            nav.marks.erase(nav.marks.begin() + remove);
        else {
            if (nav.marks.size() >= maxBookmarks) {
                showToast(L"书签数量已达上限", true);
                return;
            }
            Bookmark mark{s.page, (s.scroll - topOf(s.page)) / s.scale, s.horizontal / s.scale, s.rotation};
            auto same = [&](Bookmark m) { return m.page == mark.page && m.rotation == mark.rotation && std::abs(m.offset - mark.offset) < 1 &&
                                                 std::abs(m.horizontal - mark.horizontal) < 1; };
            auto it = std::find_if(nav.marks.begin(), nav.marks.end(), same);
            if (it == nav.marks.end())
                it = nav.marks.insert(nav.marks.begin(), mark);
            else
                showToast(L"此位置已有书签");
            nav.offset() = (it - nav.marks.begin()) * nav.rowHeight();
        }
        if (storage) storage->writeBookmarks(s.path, nav.marks);
        else if (!smoke) showToast(L"数据目录不可用，书签仅本次有效", true);
        invalidate();
    }
    double chapterIndent(int depth) const {
        return 10 + std::min(depth * 14., sidebarWidth() - 122);
    }
    void sidebarClick(double x, double y) {
        auto &s = *doc();
        auto &nav = s.reader;
        int button = readerHit(x, y);
        if (button >= 0 && button <= 4) {
            cancelPreview(s);
            if (!button) nav.open = !nav.open;
            else nav.tab = ReaderTab(button - 1);
            if (nav.limited && nav.open && nav.tab == ReaderTab::Outline)
                showToast(L"目录过大或有循环，已显示部分章节", true);
            nav.followedPage = -1;
            sidebarHover = -1;
            layout();
            return;
        }
        if (button == 5) {
            editBookmark();
            return;
        }
        if (y < listTop() || y >= height() - 8) return;
        auto [first, end] = visibleRows();
        int row = int((y - listTop() + nav.offset()) / nav.rowHeight());
        if (row < first || row >= end) return;
        if (nav.tab == ReaderTab::Thumbnails)
            jump({row});
        else if (nav.tab == ReaderTab::Bookmarks) {
            auto m = nav.marks[row];
            if (x >= sidebarWidth() - 38) editBookmark(row);
            else jump({m.page, m.horizontal, m.offset}, true, m.rotation);
        } else if (nav.tab == ReaderTab::Notes) {
            auto note = nav.notes[row];
            if (note.page < 0 || note.page >= int(s.pages.size())) return;
            Bounds box;
            selected.reset();
            if (note.stroke >= 0) {
                const auto &stroke = s.history.current()[note.stroke];
                selected = stroke.id;
                s.hidden = false;
                box = bounds(stroke);
            } else box = nav.external[note.foreign].box;
            jump({note.page, (box.l + box.r) / 2, (box.t + box.b) / 2}, false, 0, true);
        } else {
            int index = nav.visible[row];
            auto &chapter = nav.chapters[index];
            if (nav.hasChildren(index) && (x < chapterIndent(chapter.depth) + 24 || chapter.target.page < 0)) {
                chapter.expanded = !chapter.expanded;
                nav.rebuild();
                invalidate();
            } else if (chapter.target.page >= 0)
                jump(chapter.target);
            else
                showToast(L"此章节没有可用的文档内目标");
        }
    }
    // Rotate around the canonical page origin and translate into the displayed
    // bounding box. This is also used for uncommitted ink and thumbnails.
    static D2D1::Matrix3x2F pageTransform(int rotation, D2D1_RECT_F area) {
        switch (rotation) {
        case 1: return {0, 1, -1, 0, area.right + area.top, area.top - area.left};
        case 2: return {-1, 0, 0, -1, area.left + area.right, area.top + area.bottom};
        case 3: return {0, -1, 1, 0, area.left - area.top, area.bottom + area.left};
        default: return D2D1::Matrix3x2F::Identity();
        }
    }
    static D2D1_RECT_F baseArea(int rotation, D2D1_RECT_F area) {
        if (!(rotation % 2)) return area;
        return {area.left, area.top, area.left + area.bottom - area.top, area.top + area.right - area.left};
    }
    void paintThumbnail(int i, float y, float w) {
        auto &s = *doc();
        auto size = s.shown(i);
        double scale = std::min((w - 48.) / std::max(1., size.w), 142. / std::max(1., size.h));
        float dx = float(size.w * scale / 2), dy = float(size.h * scale / 2);
        D2D1_RECT_F area{w / 2 - dx, y + 78 - dy, w / 2 + dx, y + 78 + dy};
        rect(area, {255, 255, 255});
        if (auto it = s.thumbnails.find(i); it != s.thumbnails.end()) {
            auto &c = it->second;
            if (!c.gpu && !c.cpu.pixels.empty()) {
                auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                target->CreateBitmap(D2D1::SizeU(c.cpu.width, c.cpu.height), c.cpu.pixels.data(),
                                     c.cpu.width * 4, props, &c.gpu);
            }
            if (c.gpu) {
                target->SetTransform(pageTransform(s.rotation, area));
                target->DrawBitmap(c.gpu.Get(), baseArea(s.rotation, area));
                target->SetTransform(D2D1::Matrix3x2F::Identity());
            }
            else centeredText(L"预览不可用", area, Theme::muted, false, true);
        }
        color(i == s.page ? Theme::accent : Color{216, 222, 232});
        target->DrawRectangle(area, brush.Get(), i == s.page ? 2.f : 1.f);
        centeredText(std::to_wstring(i + 1), {8, y + 152, w - 8, y + 178},
                     i == s.page ? Theme::accent : Theme::text, false, true);
    }
    void paintSidebar() {
        const float w = float(sidebarWidth());
        if (!w) return;
        auto &s = *doc();
        auto &nav = s.reader;
        float y = float(header()), bottom = float(height());
        rect({0, y, w, bottom}, Theme::surface);
        rect({w - 1, y, w, bottom}, {221, 226, 235});
        for (int i = 1; i <= 4; ++i) paintReaderButton(i);
        rect({12, y + 49, w - 12, y + 50}, {228, 232, 240});
        if (nav.tab == ReaderTab::Bookmarks) {
            auto box = readerButton(5);
            rect(box, tintSurface(Theme::accent, hoverControl == 65 ? .18 : .09), 9);
            readerGlyph(target.Get(), brush.Get(), roundStyle.Get(), ReaderGlyph::Add,
                        {w / 2 - 63, box.top, w / 2 - 43, box.bottom}, Theme::accent);
            centeredText(L"添加当前位置", {34, box.top, w - 12, box.bottom}, Theme::accent, false, true);
        }
        float top = float(listTop());
        auto [first, end] = visibleRows();
        if (end == 0)
            centeredText(nav.tab == ReaderTab::Outline ? L"此 PDF 没有内嵌目录" :
                         nav.tab == ReaderTab::Notes ? L"暂无批注" : L"暂无个人书签",
                         {8, top + 20, w - 8, top + 58}, Theme::muted, false, true);
        target->PushAxisAlignedClip({0, top, w, bottom - 8}, D2D1_ANTIALIAS_MODE_ALIASED);
        for (int row = first; row < end; ++row) {
            y = top + float(row * nav.rowHeight() - nav.offset());
            int page = row;
            if (nav.tab == ReaderTab::Outline) page = nav.chapters[nav.visible[row]].target.page;
            if (nav.tab == ReaderTab::Bookmarks) page = nav.marks[row].page;
            if (nav.tab == ReaderTab::Notes) page = nav.notes[row].page;
            const auto tone = page == s.page ? Theme::accent : Theme::text;
            if (page == s.page || row == sidebarHover)
                rect({8, y + 1, w - 8, y + float(nav.rowHeight()) - 1},
                     page == s.page ? tintSurface(Theme::accent, .11) : Theme::inset, 9);
            if (nav.tab == ReaderTab::Thumbnails) {
                paintThumbnail(row, y, w);
                continue;
            }
            auto number = std::to_wstring(page + 1);
            if (nav.tab == ReaderTab::Notes) {
                auto note = nav.notes[row];
                Color dot = Theme::muted;
                std::wstring label;
                if (note.stroke >= 0) {
                    const auto &stroke = s.history.current()[note.stroke];
                    static constexpr const wchar_t *labels[]{L"手写", L"荧光笔", L"矩形", L"椭圆", L"直线", L"箭头",
                                                             L"文字高亮", L"下划线"};
                    label = labels[int(stroke.kind)];
                    dot = stroke.color;
                    dot.a = 255;
                } else label = L"PDF · " + nav.external[note.foreign].label;
                rect({17, y + 14, 26, y + 23}, dot, 4);
                text(label, {34, y + 9, w - 56, y + 30}, tone);
                centeredText(number, {w - 52, y, w - 10, y + 38}, Theme::muted, false, true);
            } else if (nav.tab == ReaderTab::Bookmarks) {
                auto m = nav.marks[row];
                int percent = int(std::clamp(m.offset / std::max(1., turnedSize(s.pages[page], m.rotation).h), 0., 1.) * 100);
                text(L"第 " + number + L" 页  ·  " + std::to_wstring(percent) + L"%",
                     {20, y + 9, w - 40, y + 30}, tone);
                readerGlyph(target.Get(), brush.Get(), roundStyle.Get(), ReaderGlyph::Remove,
                            {w - 38, y, w - 8, y + 38}, Theme::muted);
            } else {
                int index = nav.visible[row];
                const auto &c = nav.chapters[index];
                float x = float(chapterIndent(c.depth));
                if (nav.hasChildren(index))
                    readerGlyph(target.Get(), brush.Get(), roundStyle.Get(),
                                c.expanded ? ReaderGlyph::Expanded : ReaderGlyph::Collapsed,
                                {x, y, x + 24, y + 38}, tone);
                text(c.title, {x + 25, y + 9, w - 51, y + 29}, tone);
                if (page >= 0) centeredText(number, {w - 50, y, w - 10, y + 38}, Theme::muted, false, true);
            }
        }
        const double extent = nav.count(int(s.pages.size())) * nav.rowHeight();
        double view = bottom - 8 - top;
        if (extent > view && view > 0) {
            float thumb = float(std::max(16., view * view / extent));
            y = top + float(nav.offset() * (view - thumb) / (extent - view));
            rect({w - 6, y, w - 3, y + thumb}, {178, 190, 211}, 1.5f);
        }
        target->PopAxisAlignedClip();
    }
    void updateTooltips() {
        if (!tooltips)
            return;
        readerTips();
        const wchar_t *labels[] = {L"指针选择 · 移动 / 删除笔记",
                                   L"笔 1 · 再次点击设置",
                                   L"笔 2 · 再次点击设置",
                                   L"整笔橡皮 · 擦除整条笔迹",
                                   L"荧光笔 · 再次点击设置",
                                   L"形状 · 再次点击设置",
                                   L"撤销", L"重做", L"保存", L"搜索正文"};
        const int commands[] = {30, 31, 32, 33, 34, 35, 15, 16, 14, 19};
        const auto tb = toolbar();
        for (int i = 0; i < 10; ++i) {
            const double y = tb.top + toolsTop() + i * 46 + (i >= 6 ? 12 : 0) - panelScroll;
            const double top = std::max(double(tb.top) + toolsTop() - 2, y);
            const double bottom = std::min(double(tb.bottom) - 6, y + 42);
            TOOLINFOW info{};
            info.cbSize = sizeof(info);
            info.hwnd = window;
            info.uId = UINT_PTR(i + 1);
            info.uFlags = TTF_SUBCLASS | TTF_TRANSPARENT;
            if (bottom > top)
                info.rect = {LONG(tb.left * dpi()), LONG(top * dpi()), LONG(tb.right * dpi()),
                             LONG(bottom * dpi())};
            const auto chord = shortcuts.forCommand(commands[i]);
            tooltipLabels[size_t(i)] = std::wstring(labels[i]) + (chord.key ? L" · " + chordLabel(chord) : L"");
            info.lpszText = tooltipLabels[size_t(i)].data();
            if (!SendMessageW(tooltips, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&info))) {
                info.uFlags = TTF_SUBCLASS | TTF_TRANSPARENT;
                info.lpszText = tooltipLabels[size_t(i)].data();
                SendMessageW(tooltips, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
            } else {
                if (bottom > top)
                    info.rect = {LONG(tb.left * dpi()), LONG(top * dpi()), LONG(tb.right * dpi()),
                                 LONG(bottom * dpi())};
                else
                    info.rect = {};
                SendMessageW(tooltips, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&info));
                info.lpszText = tooltipLabels[size_t(i)].data();
                SendMessageW(tooltips, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&info));
            }
        }
    }
    void hover(double x, double y) {
        int next = toolHit(x, y);
        if (!doc() && next < 0)
            next = homeHit(x, y);
        if (y < header()) {
            if (x < 44)
                next = 24;
            else if (x >= fileLeft() && x < fileEdge())
                next = 20;
            else if (x > width() - 138)
                next = 21 + std::min(2, int((x - width() + 138) / 46));
        }
        if (int button = readerHit(x, y); button >= 0) next = 60 + button;
        int row = -1;
        if (sidebarWidth() && x < sidebarWidth() && y >= listTop())
            row = int((y - listTop() + doc()->reader.offset()) / doc()->reader.rowHeight());
        bool edge = x >= width() - 24 && x <= width() && y >= header() && y <= height() && rail().enabled();
        if (edge != railHover || sidebarHover != row) {
            railHover = edge;
            sidebarHover = row;
            invalidate();
        }
        if (next != hoverControl) {
            hoverControl = next;
            invalidate();
        }
    }
    static double pointerSampleTime(const POINTER_INFO &info) {
        LARGE_INTEGER frequency{}, now{};
        if (info.PerformanceCount && QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&now))
            return inputTime() -
                   double(now.QuadPart - LONGLONG(info.PerformanceCount)) / double(frequency.QuadPart);
        return info.dwTime ? inputTime() - double(DWORD(GetTickCount() - info.dwTime)) / 1000 : inputTime();
    }
    void invalidate() {
        InvalidateRect(window, nullptr, FALSE);
    }
    bool presentationPaused() const {
        return minimized || IsIconic(window) || (!smoke && !IsWindowVisible(window));
    }
    void presentInkIfDue(double now = inputTime()) {
        if (presentationPaused()) return;
        // WM_PAINT has lower priority than pointer input. A long input queue must
        // not hide wet ink until the queue drains. Render at a bounded frame rate.
        if (now >= nextInkPresent && (smoke || GetUpdateRect(window, nullptr, FALSE))) {
            if (smoke)
                paint(); // Hidden test windows have no visible update region.
            else
                UpdateWindow(window);
        }
    }
    void recoverLater(Session &session) {
        RuntimeStage stage(RuntimeThread::Ui, "ui.recovery-queue");
        if (!storage || session.loading || session.preserveRecovery || smoke)
            return;
        if (session.history.dirty())
            storage->write(
                {session.path, session.sourceStamp, session.sourceSize, session.history.current()});
        else
            storage->erase(session.path);
    }
    void rememberView() {
        auto *s = doc();
        if (storage && s && !s->loading && !smoke)
            storage->writeView(s->path, {s->page, s->scale, s->scroll, s->horizontal, s->fit, s->hidden, s->rotation, s->spread, s->whole});
    }
    std::string settingsText() const {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << "PBSET1 " << dark << ' ' << leftHand << " 0 " << int(shapeKind);
        for (double w : widths)
            out << ' ' << w;
        for (auto c : colors)
            out << ' ' << int(c.r) << ' ' << int(c.g) << ' ' << int(c.b) << ' ' << int(c.a);
        for (auto c : palette)
            out << ' ' << int(c.r) << ' ' << int(c.g) << ' ' << int(c.b) << ' ' << int(c.a);
        out << " PBUI2 " << toolbarDraggable << ' ' << toolbarMoved << ' ' << toolbarAnchorX << ' '
            << toolbarAnchorY;
        shortcuts.write(out);
        return out.str();
    }
    void persistSettings() {
        if (storage && !smoke)
            storage->writeSettings(settingsText());
    }
    void loadSettings() {
        if (storage) parseSettings(storage->readSettings());
    }
    void parseSettings(const std::string &data) {
        std::istringstream in(data);
        in.imbue(std::locale::classic());
        std::string magic;
        bool d, l;
        int t, k;
        auto sizes = widths;
        auto cs = colors;
        auto ps = palette;
        if (!(in >> magic >> d >> l >> t >> k) || magic != "PBSET1" || t < 0 || t > 5 || k < 2 || k > 5)
            return;
        for (auto &w : sizes)
            if (!(in >> w) || !std::isfinite(w) || w <= 0 || w > 80)
                return;
        for (auto *group : {&cs[0], &ps[0]}) {
            int count = group == &cs[0] ? 6 : 8;
            for (int i = 0; i < count; ++i) {
                int r, g, b, a;
                if (!(in >> r >> g >> b >> a) || r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255 ||
                    a < 0 || a > 255)
                    return;
                group[i] = {uint8_t(r), uint8_t(g), uint8_t(b), uint8_t(a)};
            }
        }
        dark = d;
        leftHand = l;
        tool = 0; // Every launch starts with the pointer, including legacy saved settings.
        shapeKind = static_cast<Kind>(k);
        widths = sizes;
        widths[3] = eraserWidth; // Old saved sizes do not enlarge whole-stroke hit testing.
        colors = cs;
        palette = ps;
        std::string extension;
        bool drag, moved;
        double x, y;
        if (in >> extension >> drag >> moved >> x >> y; extension == "PBUI2" && in && std::isfinite(x) &&
                                                        std::isfinite(y) && x >= 0 && x <= 1 && y >= 0 &&
                                                        y <= 1) {
            toolbarDraggable = drag;
            toolbarMoved = moved;
            toolbarAnchorX = x;
            toolbarAnchorY = y;
            shortcuts.read(in); // Optional extension; older settings keep the default shortcuts.
        }
    }
    void color(Color c) {
        brush->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f));
    }
    void rect(D2D1_RECT_F r, Color c, float radius = 0) {
        color(c);
        if (radius)
            target->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush.Get());
        else
            target->FillRectangle(r, brush.Get());
    }
    void text(const std::wstring &t, D2D1_RECT_F r, Color c = {45, 48, 55, 255}, bool tiny = false) {
        color(c);
        target->DrawTextW(t.c_str(), UINT32(t.size()), tiny ? smallFormat.Get() : format.Get(), r,
                          brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    void releaseGraphics() {
        RuntimeStage stage(RuntimeThread::Ui, "d2d.releaseGraphics");
        liveBrush.Reset();
        liveTarget.Reset();
        liveValid = inkValid = false;
        inkBrush.Reset();
        inkTarget.Reset();
        inkPixels = {};
        inkUnavailable = false;
        icons.release();
        target.Reset();
        brush.Reset();
        shapes.clear();
        inkTiles.clear();
        for (auto &s : sessions) {
            s.thumbnails.clear();
            for (auto &[i, c] : s.cache) {
                (void)i;
                c.gpu.Reset();
            }
        }
    }
    bool graphics() {
        RuntimeStage stage(RuntimeThread::Ui, "d2d.CreateHwndRenderTarget");
        if (target)
            return true;
        RECT r{};
        GetClientRect(window, &r);
        auto hr = factory->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(window, D2D1::SizeU(r.right, r.bottom),
                                             D2D1_PRESENT_OPTIONS_IMMEDIATELY),
            &target);
        if (FAILED(hr))
            return false;
        target->SetDpi(float(GetDpiForWindow(window)), float(GetDpiForWindow(window)));
        target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        icons.load(instance);
        if (FAILED(target->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &brush))) {
            releaseGraphics();
            return false;
        }
        return true;
    }
    bool inkGraphics() {
        if (inkUnavailable)
            return false;
        // Supersample only the visible transparent ink overlay, never every PDF page.
        const double physical = width() * height() * dpi() * dpi();
        if (physical <= 0 || physical > 16 * 1024 * 1024)
            return false;
        const double quality = std::min(2.0, std::sqrt((16.0 * 1024 * 1024) / physical));
        const auto pixels = D2D1::SizeU(UINT32(std::ceil(width() * dpi() * quality)),
                                        UINT32(std::ceil(height() * dpi() * quality)));
        if (inkTarget && inkPixels.width == pixels.width && inkPixels.height == pixels.height)
            return true;
        inkBrush.Reset();
        inkTarget.Reset();
        const auto size = D2D1::SizeF(float(width()), float(height()));
        inkValid = liveValid = false;
        liveBrush.Reset();
        liveTarget.Reset();
        const auto pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        if (FAILED(target->CreateCompatibleRenderTarget(
                &size, &pixels, &pixelFormat, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkTarget))) {
            inkUnavailable = true;
            return false;
        }
        inkPixels = pixels;
        inkTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (FAILED(inkTarget->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &inkBrush))) {
            inkTarget.Reset();
            inkUnavailable = true;
            return false;
        }
        return true;
    }
    ComPtr<ID2D1PathGeometry> pathGeometry(const Stroke &s, size_t begin, size_t end) {
        geometryPointsBuilt += end - begin;
        ComPtr<ID2D1PathGeometry> g;
        factory->CreatePathGeometry(&g);
        ComPtr<ID2D1GeometrySink> sink;
        if (!g || FAILED(g->Open(&sink)))
            return {};
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        // Analytic round nibs avoid both polygonal caps at high zoom and dozens
        // of allocated contour vertices per input point. One winding fill unions
        // the nibs and their exterior tangents before applying antialiasing.
        for (size_t i = begin; i < end; ++i) {
            const auto p = s.points[i];
            const float x = float(p.x), y = float(p.y), r = float(std::max(.03, p.width / 2));
            const float k = r * .5522847498307936f;
            sink->BeginFigure(D2D1::Point2F(x + r, y), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x + r, y + k),
                                               D2D1::Point2F(x + k, y + r), D2D1::Point2F(x, y + r)));
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x - k, y + r),
                                               D2D1::Point2F(x - r, y + k), D2D1::Point2F(x - r, y)));
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x - r, y - k),
                                               D2D1::Point2F(x - k, y - r), D2D1::Point2F(x, y - r)));
            sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x + k, y - r),
                                               D2D1::Point2F(x + r, y - k), D2D1::Point2F(x + r, y)));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            std::array<Point, 4> corners;
            if (i > begin && nibTangents(s.points[i - 1], p, corners)) {
                sink->BeginFigure(D2D1::Point2F(float(corners[0].x), float(corners[0].y)),
                                  D2D1_FIGURE_BEGIN_FILLED);
                for (size_t j = 1; j < corners.size(); ++j)
                    sink->AddLine(D2D1::Point2F(float(corners[j].x), float(corners[j].y)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            }
        }
        if (FAILED(sink->Close()))
            return {};
        return g;
    }
    Bounds partBounds(const Stroke &s, size_t begin, size_t end) {
        Bounds box{1e30, 1e30, -1e30, -1e30};
        for (size_t i = begin; i < end; ++i) {
            const auto p = s.points[i];
            const double r = std::max(.03, p.width / 2);
            box.l = std::min(box.l, p.x - r);
            box.r = std::max(box.r, p.x + r);
            box.t = std::min(box.t, p.y - r);
            box.b = std::max(box.b, p.y + r);
        }
        return box;
    }
    void inkPath(ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b, const Stroke &s, const Bounds *clip = nullptr) {
        // Fixed-size geometry avoids tessellating thousands of intersecting disc contours
        // as one ever-growing path. Immutable chunks retain their Direct2D tessellation.
        constexpr size_t step = 24;
        auto &cache = shapes[s.id];
        const size_t complete = (s.points.size() - 1) / step;
        if (cache.points > s.points.size())
            cache = {};
        while (cache.chunks.size() < complete) {
            const size_t start = cache.chunks.size() * step;
            cache.chunks.push_back(pathGeometry(s, start, start + step + 1));
            cache.boxes.push_back(partBounds(s, start, start + step + 1));
        }
        if (cache.points != s.points.size()) {
            const size_t start = complete * step;
            cache.tail =
                start + 1 < s.points.size() || !complete ? pathGeometry(s, start, s.points.size()) : nullptr;
            cache.tailBox = partBounds(s, start, s.points.size());
            cache.points = s.points.size();
        }
        auto visible = [&](Bounds box) {
            return !clip || (box.l <= clip->r && box.r >= clip->l && box.t <= clip->b && box.b >= clip->t);
        };
        for (size_t i = 0; i < cache.chunks.size(); ++i)
            if (cache.chunks[i] && visible(cache.boxes[i]))
                rt->FillGeometry(cache.chunks[i].Get(), b);
        if (cache.tail && visible(cache.tailBox))
            rt->FillGeometry(cache.tail.Get(), b);
    }
    void strokeShape(ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b, const Stroke &s) {
        const auto a = s.points.front(), z = s.points.back();
        const auto box = D2D1::RectF(float(std::min(a.x, z.x)), float(std::min(a.y, z.y)),
                                     float(std::max(a.x, z.x)), float(std::max(a.y, z.y)));
        if (s.kind == Kind::Highlight || s.kind == Kind::Underline) {
            auto fill = markupFill(s);
            rt->FillRectangle(D2D1::RectF(float(fill.l), float(fill.t), float(fill.r), float(fill.b)), b);
        } else if (s.kind == Kind::Rectangle)
            rt->DrawRectangle(box, b, float(s.width), roundStyle.Get());
        else if (s.kind == Kind::Ellipse)
            rt->DrawEllipse(
                D2D1::Ellipse(D2D1::Point2F((box.left + box.right) / 2, (box.top + box.bottom) / 2),
                              (box.right - box.left) / 2, (box.bottom - box.top) / 2),
                b, float(s.width), roundStyle.Get());
        else {
            rt->DrawLine(D2D1::Point2F(float(a.x), float(a.y)), D2D1::Point2F(float(z.x), float(z.y)), b,
                         float(s.width), roundStyle.Get());
            if (s.kind == Kind::Arrow) {
                const double angle = std::atan2(z.y - a.y, z.x - a.x), length = std::max(7.0, s.width * 5);
                for (double offset : {-.45, .45})
                    rt->DrawLine(D2D1::Point2F(float(z.x - length * std::cos(angle + offset)),
                                               float(z.y - length * std::sin(angle + offset))),
                                 D2D1::Point2F(float(z.x), float(z.y)), b, float(s.width), roundStyle.Get());
            }
        }
    }
    InkKey currentInkKey() {
        auto *s = doc();
        return {s->id,
                s->history.revision,
                gesture == Gesture::Erase ? eraseRevision : 0,
                gesture == Gesture::Move && selected ? *selected : 0,
                s->scale,
                s->scroll,
                s->horizontal,
                width(),
                height(),
                dpi(),
                header(),
                paperLeft(),
                paperRight()};
    }
    double topOf(int index) const {
        auto *s = doc();
        if (!s) return 20;
        int columns = s->columns(), count = int(s->pages.size());
        int rows = (count + columns - 1) / columns;
        if (s->pageOffsets.size() != size_t(rows + 1)) {
            s->pageOffsets.assign(1, 0.);
            for (int i = 0; i < count; i += columns)
                s->pageOffsets.push_back(s->pageOffsets.back() + s->rowSize(i).h);
        }
        int row = index >= count ? rows : std::max(0, index) / columns;
        return 20 + s->pageOffsets[row] * s->scale + row * 18.;
    }
    double pageLeft(int index) const {
        auto *s = doc();
        if (!s) return 32;
        double available = paperRight() - paperLeft();
        double second = s->spread && index % 2 ? s->shown(index - 1).w * s->scale + 14 : 0;
        return paperLeft() + std::max(0., (available - s->rowWidth(index)) / 2) + second - s->horizontal;
    }
    void fitScale(Session &s) {
        if (s.pages.empty()) return;
        const auto row = s.rowSize(s.page);
        double scale = (paperRight() - paperLeft() - s.gap(s.page)) / std::max(1., row.w);
        if (s.whole) scale = std::min(scale, (bodyHeight() - 40) / std::max(1., row.h));
        scale = std::clamp(scale, .1, 4.);
        if (std::abs(scale - s.scale) < .00001) return;
        const double offset = (s.scroll + 20 - topOf(s.page)) / s.scale;
        s.scale = scale;
        s.scroll = topOf(s.page) - 20 + offset * scale;
        s.horizontal = 0;
        engine->cancelRender(s.id);
        s.pending = -1;
        s.pendingTicket = 0;
    }
    double totalHeight() const {
        auto *s = doc();
        return s ? topOf(int(s->pages.size())) : 0;
    }
    void clampScroll() {
        double widest = 0;
        if (auto *s = doc()) {
            s->scroll = std::clamp(s->scroll, 0.0, std::max(0.0, totalHeight() - bodyHeight() + 20));
            if (railDocument != s->id) {
                railDocument = s->id;
                railUntil = 0;
                railHover = false;
            } else if (s->scroll != lastScroll) {
                s->reader.linkTicket = 0;
                railUntil = inputTime() + .95;
            }
            lastScroll = s->scroll;
            for (int i = 0; i < int(s->pages.size()); i += s->columns())
                widest = std::max(widest, s->rowWidth(i));
            s->horizontal = std::clamp(s->horizontal, 0.0, std::max(0.0, widest - (width() - sidebarWidth() - 148)));
        }
        // Wacom's default PanLeft/Right mapping uses a native scrollbar, not a
        // horizontal wheel. Publish a real range/position for driver discovery.
        // The custom full-client frame has no nonclient scrollbar to paint.
        const double viewport = std::max(1.0, width() - sidebarWidth() - 148);
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL};
        info.nPage = UINT(std::clamp(std::round(viewport * dpi()), 1.0, 1e9));
        info.nMax = int(std::clamp(std::ceil(std::max(widest, viewport) * dpi()), 1.0, 1e9)) - 1;
        info.nPos = doc() ? int(std::clamp(std::round(doc()->horizontal * dpi()), 0.0, 1e9)) : 0;
        if (info.nMax != horizontalScrollInfo.nMax || info.nPage != horizontalScrollInfo.nPage ||
            info.nPos != horizontalScrollInfo.nPos || !horizontalScrollInfo.cbSize) {
            horizontalScrollInfo = info; // Set before USER32 can reenter layout.
            SetScrollInfo(window, SB_HORZ, &info, FALSE);
        }
    }
    // Find the first page whose bottom reaches y. A jump to the last page
    // should not do window geometry queries for all preceding pages.
    int firstPageAt(double y) const {
        auto *s = doc();
        int lo = 0, hi = int(s->pages.size());
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (topOf(mid) + s->rowSize(mid).h * s->scale < y) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }
    int pageAt(double x, double y, bool requireInside = true) {
        auto *s = doc();
        if (!s || s->loading)
            return -1;
        if (requireInside && (x < paperLeft() || x > paperRight()))
            return -1;
        double py = y - header() + s->scroll;
        int i = firstPageAt(py);
        if (i >= int(s->pages.size()) || py < topOf(i)) return -1;
        if (!requireInside) {
            if (s->spread && i + 1 < int(s->pages.size())) {
                if (s->page == i + 1 && pageLeft(i + 1) < paperRight()) return i + 1;
                if (pageLeft(i + 1) <= paperLeft() + 14) return i + 1;
            }
            return i;
        }
        for (int j = i; j < i + s->columns() && j < int(s->pages.size()); ++j) {
            double left = pageLeft(j);
            if (x >= left && x <= left + s->shown(j).w * s->scale &&
                py <= topOf(j) + s->shown(j).h * s->scale) return j;
        }
        return -1;
    }
    Point pagePoint(double x, double y, int page, double w = 1.5) {
        auto *s = doc();
        return originalPoint({(x - pageLeft(page)) / s->scale,
                              (y - header() + s->scroll - topOf(page)) / s->scale, w}, s->pages[page], s->rotation);
    }
    void updateFields() {
        auto *s = doc();
        const bool enabled = s && !s->loading;
        auto update = [&](HWND edit, const std::wstring &value) {
            if (GetFocus() != edit) {
                wchar_t previous[128]{};
                GetWindowTextW(edit, previous, 128);
                if (value != previous)
                    SetWindowTextW(edit, value.c_str());
            }
            if (bool(IsWindowEnabled(edit)) != enabled)
                EnableWindow(edit, enabled);
        };
        update(pageEdit, enabled ? std::to_wstring(s->page + 1) : L"—");
        update(zoomEdit, enabled ? std::to_wstring(int(std::round(s->scale * 100))) + L"%" : L"—");
    }
    void layout() {
        RuntimeStage stage(RuntimeThread::Ui, "ui.layout");
        if (!window || presentationPaused() || (windowMoving && !windowResizing))
            return;
        stopInertia();
        if (gesture != Gesture::None)
            finishGesture();
        const UINT currentDpi = GetDpiForWindow(window);
        if (currentDpi != fontDpi) {
            HFONT next = CreateFontW(-MulDiv(14, currentDpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     DEFAULT_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
            for (HWND edit : {pageEdit, zoomEdit, searchEdit})
                SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(next), TRUE);
            if (font)
                DeleteObject(font);
            font = next;
            fontDpi = currentDpi;
        }
        if (auto *s = doc(); s && !s->loading && s->fit && !fitGuard) {
            fitGuard = true;
            fitScale(*s);
            fitGuard = false;
        }
        auto factor = dpi();
        const auto navigationBox = navigation();
        MoveWindow(pageEdit, int((navigationBox.left + 10) * factor), int(9 * factor), int(48 * factor),
                   int(22 * factor), TRUE);
        MoveWindow(zoomEdit, int((navigationBox.left + 146) * factor), int(9 * factor), int(76 * factor),
                   int(22 * factor), TRUE);
        ShowWindow(pageEdit, header() && !closePrompt ? SW_SHOW : SW_HIDE);
        ShowWindow(zoomEdit, header() && !closePrompt ? SW_SHOW : SW_HIDE);
        const auto input = searchField();
        const auto countBox = searchCountBox();
        TEXTMETRICW metrics{};
        HDC dc{};
        { RuntimeStage getDC(RuntimeThread::Ui, "gdi.layout.GetDC"); dc = GetDC(window); }
        auto previousFont = SelectObject(dc, font);
        GetTextMetricsW(dc, &metrics);
        SelectObject(dc, previousFont);
        { RuntimeStage releaseDC(RuntimeThread::Ui, "gdi.layout.ReleaseDC"); ReleaseDC(window, dc); }
        const double fieldHeight = (metrics.tmHeight + 2.0) / factor;
        MoveWindow(searchEdit, int((input.left + 4) * factor),
                   int(((input.top + input.bottom - fieldHeight) / 2) * factor),
                   int((countBox.left - 6 - (input.left + 4)) * factor), int(fieldHeight * factor), TRUE);
        ShowWindow(searchEdit, searchVisible && !closePrompt ? SW_SHOW : SW_HIDE);
        clampScroll();
        updateFields();
        updateTooltips();
        invalidate();
        requestPage();
    }
    D2D1_RECT_F searchBox() const {
        return D2D1::RectF(float(width() - 390), float(header() + 8), float(width() - 24), float(header() + 78));
    }
    D2D1_RECT_F searchField() const {
        const auto r = searchBox();
        return D2D1::RectF(r.left + 8, r.top + 8, r.right - 112, r.top + 40);
    }
    D2D1_RECT_F searchCountBox() const {
        const auto field = searchField();
        const auto r = searchBox();
        return D2D1::RectF(field.right - 76, r.top + 16, field.right - 10, r.top + 38);
    }
    D2D1_RECT_F searchButton(int index) const {
        const auto r = searchBox();
        const float x = r.right - 106 + index * 32;
        return D2D1::RectF(x, r.top + 8, x + 32, r.top + 40);
    }
    bool searchKey(WPARAM key, bool ctrl, bool shift) {
        if (key == 'A' && ctrl) {
            SendMessageW(searchEdit, EM_SETSEL, 0, -1);
            return true;
        }
        if (key == VK_ESCAPE) {
            closeSearch();
            return true;
        }
        if (key == VK_RETURN || key == VK_F3) {
            navigateSearch(shift ? -1 : 1);
            return true;
        }
        return false;
    }
    void closeSearch() {
        searchVisible = false;
        ShowWindow(searchEdit, SW_HIDE);
        KillTimer(window, 3);
        if (auto *s = doc()) {
            engine->cancelText(s->id);
            s->pendingText = -1;
            s->textTicket = nextTextTicket++;
            s->query.clear();
            s->matches.clear();
            s->searchIndex = -1;
        }
        if (GetFocus() == searchEdit)
            SetFocus(window);
        invalidate();
    }
    void openSearch() {
        if (!doc() || doc()->loading || closePrompt)
            return;
        finishGesture();
        stopInertia();
        closePanel();
        searchVisible = true;
        layout();
        SetFocus(searchEdit);
        SendMessageW(searchEdit, EM_SETSEL, 0, -1);
        if (doc()->query.empty())
            restartSearch();
    }
    void restartSearch() {
        KillTimer(window, 3);
        auto *s = doc();
        if (!searchVisible || !s || s->loading)
            return;
        wchar_t value[257]{};
        GetWindowTextW(searchEdit, value, 257);
        engine->cancelText(s->id);
        s->textTicket = nextTextTicket++;
        s->pendingText = -1;
        s->query = value;
        if (s->query.find_first_not_of(L" \t\r\n\u3000") == std::wstring::npos)
            s->query.clear();
        s->matches.clear();
        s->searchPage = s->searchSkipped = 0;
        s->searchIndex = -1;
        s->searchLimited = false;
        requestText();
        invalidate();
    }
    void navigateSearch(int direction) {
        auto *s = doc();
        if (!s || s->matches.empty())
            return;
        stopInertia();
        s->searchIndex = s->searchIndex < 0 ? (direction < 0 ? int(s->matches.size()) - 1 : 0)
            : (s->searchIndex + direction + int(s->matches.size())) % int(s->matches.size());
        const auto &m = s->matches[s->searchIndex];
        recordJump();
        s->page = m.page;
        if (s->fit) fitScale(*s);
        auto box = turnedBox(m.boxes.front(), s->pages[m.page], s->rotation);
        s->scroll = topOf(m.page) + box.t * s->scale - bodyHeight() * .3;
        // Bring a match into view even at a horizontally scrolled large zoom.
        s->horizontal = 0;
        double x = pageLeft(m.page) + box.l * s->scale;
        if (x > paperRight() - 40)
            s->horizontal = x - paperLeft() - 40;
        clampScroll();
        requestPage();
        invalidate();
    }
    void requestText() {
        auto *s = doc();
        if (smoke || presentationPaused() || (windowMoving && !windowResizing) || !s || s->loading || s->pendingText >= 0 ||
            (gesture != Gesture::None && gesture != Gesture::Text) || penContact.active())
            return;
        int page = -1;
        bool search = false;
        // Protect all pages of the active selection while the rest of the cache stays bounded.
        if (s->selectionPage >= 0 && s->selectionEnd >= 0) {
            for (int p = std::min(s->selectionPage, s->selectionEnd);
                 p <= std::max(s->selectionPage, s->selectionEnd); ++p) {
                if (!s->textCache.contains(p) && !s->textErrors.contains(p)) {
                    page = p;
                    break;
                }
            }
        }
        // Visible text has priority over advancing the whole-document search.
        if (page < 0 && tool == 0) {
            std::vector<int> visible;
            for (int i = firstPageAt(s->scroll); i < int(s->pages.size()); ++i) {
                if (topOf(i) > s->scroll + bodyHeight()) break;
                visible.push_back(i);
            }
            std::stable_sort(visible.begin(), visible.end(), [&](int a, int b) {
                return std::abs(a - s->page) < std::abs(b - s->page);
            });
            // Bound prefetch too, so tiny zooms cannot cause eviction/re-read loops.
            if (visible.size() > 7)
                visible.resize(7);
            for (int candidate : visible)
                if (!s->textCache.contains(candidate) && !s->textErrors.contains(candidate)) {
                    page = candidate;
                    break;
                }
        }
        if (page < 0 && gesture == Gesture::None && searchVisible && !s->query.empty() && !s->searchLimited &&
            s->searchPage < int(s->pages.size())) {
            page = s->searchPage;
            search = true;
        }
        if (page < 0)
            return;
        s->pendingText = page;
        s->pendingSearch = search;
        s->textTicket = nextTextTicket++;
        engine->text(s->id, page, s->textTicket, search ? s->query : L"");
    }
    void paintSearch() {
        auto *s = doc();
        if (!searchVisible || !s || closePrompt)
            return;
        const auto r = searchBox();
        rect(D2D1::RectF(r.left + 1, r.top + 2, r.right + 1, r.bottom + 2), {0, 0, 0, 28}, 8);
        rect(r, {252, 253, 255, 255}, 8);
        rect(searchField(), {244, 246, 250, 255}, 4);
        auto count = std::to_wstring(s->matches.empty() ? 0 : s->searchIndex + 1) + L"/" +
                     std::to_wstring(s->matches.size()) + (s->searchLimited ? L"+" : L"");
        const auto countAlignment = smallFormat->GetTextAlignment();
        smallFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        text(count, searchCountBox(), Theme::muted, true);
        smallFormat->SetTextAlignment(countAlignment);
        centeredText(L"↑", searchButton(0), Theme::text, false, true);
        centeredText(L"↓", searchButton(1), Theme::text, false, true);
        centeredText(L"×", searchButton(2), Theme::text, false, true);
        std::wstring status = L"输入文字查找 · Enter 下一项";
        if (!s->query.empty()) {
            if (!s->searchLimited && s->searchPage < int(s->pages.size()))
                status = L"正在查找… " + std::to_wstring(s->searchPage) + L"/" + std::to_wstring(s->pages.size()) + L" 页";
            else if (s->searchLimited)
                status = L"已达 2000 项上限，请使用更具体的关键词";
            else
                status = s->matches.empty() ? L"未找到文字（扫描件需 OCR）" : L"Enter 下一项 · Shift+Enter 上一项";
            if (s->searchSkipped)
                status += L" · 跳过 " + std::to_wstring(s->searchSkipped) + L" 页";
        }
        text(status, D2D1::RectF(r.left + 12, r.top + 46, r.right - 10, r.bottom - 4), Theme::muted, true);
    }
    bool searchInput(double x, double y) {
        const auto r = searchBox();
        if (!searchVisible || x < r.left || x > r.right || y < r.top || y > r.bottom)
            return false;
        if (y >= searchButton(0).top && y <= searchButton(0).bottom && x >= searchButton(0).left) {
            if (x >= searchButton(2).left)
                closeSearch();
            else
                navigateSearch(x < searchButton(1).left ? -1 : 1);
        } else
            SetFocus(searchEdit);
        return true;
    }
    std::pair<int,int> selectionRange(const Session &s, int page) const {
        const bool reverse = s.selectionPage > s.selectionEnd ||
                             (s.selectionPage == s.selectionEnd && s.selectionFirst > s.selectionLast);
        const int first = reverse ? s.selectionEnd : s.selectionPage, last = reverse ? s.selectionPage : s.selectionEnd;
        int a = page == first ? (reverse ? s.selectionLast : s.selectionFirst) : 0;
        int z = page == last ? (reverse ? s.selectionFirst : s.selectionLast) :
                               int(s.textCache.at(page)->characters.size()) - 1;
        return {std::max(0, a), z};
    }
    bool selectionReady(const Session &s, bool copying) {
        if (s.selectionPage < 0 || s.selectionEnd < 0) return false;
        for (int page = std::min(s.selectionPage, s.selectionEnd); page <= std::max(s.selectionPage, s.selectionEnd); ++page) {
            if (!s.textCache.contains(page)) {
                showToast(s.textErrors.contains(page) ? L"选区包含无法读取的文字页" : L"正在读取选区，请稍后重试", true);
                requestText();
                return false;
            }
            if (copying && !s.textCache.at(page)->copyAllowed) {
                showToast(L"此 PDF 的权限不允许复制文字", true);
                return false;
            }
        }
        return true;
    }
    std::wstring selectionValue(const Session &s) {
        if (!selectionReady(s, true)) return {};
        std::wstring value;
        for (int page = std::min(s.selectionPage, s.selectionEnd); page <= std::max(s.selectionPage, s.selectionEnd); ++page) {
            auto [a, z] = selectionRange(s, page);
            if (z < a) continue;
            auto part = selectedText(*s.textCache.at(page), a, z);
            if (part.empty()) continue;
            if (!value.empty() && value.back() != L'\n') value += L"\r\n";
            value += part;
        }
        return value;
    }
    void markupSelection(Kind kind) {
        auto *s = doc();
        if (!s || s->loading || !selectionReady(*s, false)) return;
        auto strokes = s->history.current();
        bool high = kind == Kind::Highlight;
        Color tone = high ? colors[4] : colors[1];
        for (int page = std::min(s->selectionPage, s->selectionEnd); page <= std::max(s->selectionPage, s->selectionEnd); ++page) {
            auto [a, z] = selectionRange(*s, page);
            if (z < a) continue;
            for (auto b : textBoxes(*s->textCache.at(page), a, z)) {
                if (strokes.size() >= 100000) {
                    showToast(L"批注数量过多，请缩小选区", true);
                    return;
                }
                strokes.push_back(textMarkup(++nextStroke, *s->textCache.at(page), b, kind, tone));
            }
        }
        if (strokes.size() == s->history.current().size()) return;
        s->history.commit(std::move(strokes));
        s->selectionPage = -1;
        s->hidden = false;
        selected.reset();
        recoverLater(*s);
        invalidate();
    }
    void copyText() {
        auto *s = doc();
        if (!s) return;
        auto value = selectionValue(*s);
        if (value.empty())
            return;
        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (value.size() + 1) * sizeof(wchar_t));
        if (!memory)
            return;
        auto *data = GlobalLock(memory);
        if (!data) { GlobalFree(memory); return; }
        memcpy(data, value.c_str(), (value.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(memory);
        if (!OpenClipboard(window)) {
            GlobalFree(memory);
            showToast(L"剪贴板暂时不可用，请重试", true);
            return;
        }
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, memory))
            GlobalFree(memory);
        CloseClipboard();
    }
    void requestPage() {
        RuntimeStage stage(RuntimeThread::Ui, "ui.page-request");
        if (smoke || presentationPaused() || (windowMoving && !windowResizing))
            return;
        auto *s = doc();
        if (!s || s->loading)
            return;
        requestText();
        int nearest = pageAt(width() / 2, header() + bodyHeight() / 2, false);
        // A short spread can fit above the viewport center. Keep the requested
        // page active as long as its entire row remains visible.
        if (s->page >= 0 && s->page < int(s->pages.size())) {
            double top = topOf(s->page) - s->scroll;
            if (top >= -.5 && top + s->rowSize(s->page).h * s->scale <= bodyHeight() + .5 &&
                pageLeft(s->page) < paperRight() && pageLeft(s->page) + s->shown(s->page).w * s->scale > paperLeft())
                nearest = s->page;
        }
        if (nearest >= 0)
            s->page = nearest;
        else if (!s->pages.empty()) {
            // A very fast drag can put the viewport center in a gap.
            double center = s->scroll + bodyHeight() / 2;
            s->page = s->rowStart(std::min(firstPageAt(center - 9), int(s->pages.size()) - 1));
        }
        const auto visible = [&](int page) {
            double y = header() + topOf(page) - s->scroll;
            return y + s->shown(page).h * s->scale >= header() && y <= height();
        };
        if (s->pending >= 0) {
            if (visible(s->pending)) {
                updateFields();
                return;
            }
            engine->cancelRender(s->id);
            s->pending = -1;
            s->pendingTicket = 0;
        }
        for (int i = firstPageAt(s->scroll); i < int(s->pages.size()); ++i) {
            if (topOf(i) > s->scroll + bodyHeight()) break;
            if (!visible(i)) continue;
            auto found = s->cache.find(i);
            const double renderScale = std::clamp(s->scale * dpi(), .1, 4.0);
            if (found == s->cache.end() || std::abs(found->second.cpu.scale - renderScale) > .005) {
                cancelPreview(*s);
                s->pending = i;
                s->pendingTicket = nextRenderTicket++;
                engine->render(s->id, i, renderScale, false, s->pendingTicket);
                break;
            }
        }
        updateFields();
        requestThumbnail();
    }
    void evict() {
        size_t bytes = 0;
        for (auto &s : sessions)
            for (auto &[i, c] : s.cache) {
                (void)i;
                bytes += c.cpu.pixels.size() * 2;
            }
        constexpr size_t limit = 256 * 1024 * 1024;
        for (auto &s : sessions) {
            if (bytes <= limit)
                break;
            for (auto i = s.cache.begin(); i != s.cache.end() && bytes > limit;) {
                if (s.id != doc()->id || (std::abs(i->first - s.page) > 2 &&
                    (topOf(i->first) > s.scroll + bodyHeight() || topOf(i->first) + s.shown(i->first).h * s.scale < s.scroll))) {
                    bytes -= i->second.cpu.pixels.size() * 2;
                    i = s.cache.erase(i);
                } else
                    ++i;
            }
        }
    }
    void vectorStroke(ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b, const Stroke &stroke,
                      double left, double top, double scale, const Bounds *clip = nullptr) {
        if (stroke.points.empty())
            return;
        if (!b)
            b = inkBrush.Get();
        ComPtr<ID2D1Layer> layer;
        const bool translucent = stroke.color.a < 255 && SUCCEEDED(rt->CreateLayer(nullptr, &layer));
        if (translucent) {
            auto boundsBox = bounds(stroke);
            if (clip) {
                boundsBox.l = std::max(boundsBox.l, clip->l);
                boundsBox.t = std::max(boundsBox.t, clip->t);
                boundsBox.r = std::min(boundsBox.r, clip->r);
                boundsBox.b = std::min(boundsBox.b, clip->b);
            }
            auto box =
                D2D1::RectF(float(left + boundsBox.l * scale - 2), float(top + boundsBox.t * scale - 2),
                            float(left + boundsBox.r * scale + 2), float(top + boundsBox.b * scale + 2));
            rt->PushLayer(D2D1::LayerParameters(box, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                                D2D1::Matrix3x2F::Identity(), stroke.color.a / 255.f),
                          layer.Get());
        }
        D2D1::Matrix3x2F previous;
        rt->GetTransform(&previous);
        rt->SetTransform(D2D1::Matrix3x2F(float(scale), 0, 0, float(scale), float(left), float(top)) * previous);
        const auto c = stroke.color;
        b->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f, translucent ? 1.f : c.a / 255.f));
        if (stroke.kind == Kind::Ink || stroke.kind == Kind::Marker)
            inkPath(rt, b, stroke, clip);
        else
            strokeShape(rt, b, stroke);
        rt->SetTransform(previous);
        if (translucent)
            rt->PopLayer();
    }
    void drawStroke(const Stroke &stroke, double left, double top, double scale, bool supersample) {
        vectorStroke(supersample ? static_cast<ID2D1RenderTarget *>(inkTarget.Get()) : target.Get(),
                     supersample ? inkBrush.Get() : brush.Get(), stroke, left, top, scale);
    }
    void paintWorkingInk(const InkKey &key) {
        const auto &s = workingStroke;
        auto *session = doc();
        if (!session || s.points.empty())
            return;
        const int page = s.page;
        const double left = pageLeft(page), top = header() + topOf(page) - session->scroll,
                     scale = session->scale;
        if (session->rotation) {
            auto size = session->shown(page);
            D2D1_RECT_F area{float(left), float(top), float(left + size.w * scale), float(top + size.h * scale)};
            target->PushAxisAlignedClip({float(paperLeft()), float(header()), float(paperRight()), float(height())},
                                        D2D1_ANTIALIAS_MODE_ALIASED);
            target->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_ALIASED);
            target->SetTransform(pageTransform(session->rotation, area));
            drawStroke(s, left, top, scale, false);
            target->SetTransform(D2D1::Matrix3x2F::Identity());
            target->PopAxisAlignedClip();
            target->PopAxisAlignedClip();
            return;
        }
        if (!inkTarget) {
            drawStroke(s, left, top, scale, false);
            return;
        }
        if (!liveTarget) {
            const auto size = D2D1::SizeF(float(width()), float(height()));
            const auto livePixelFormat =
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
            if (FAILED(target->CreateCompatibleRenderTarget(&size, &inkPixels, &livePixelFormat,
                                                            D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
                                                            &liveTarget)) ||
                FAILED(liveTarget->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &liveBrush))) {
                liveTarget.Reset();
                liveBrush.Reset();
                drawStroke(s, left, top, scale, false);
                return;
            }
            liveValid = false;
        }
        const bool incremental = gesture == Gesture::Draw && (s.kind == Kind::Ink || s.kind == Kind::Marker);
        const bool reset = !liveValid || liveStroke != s.id || liveKey != key ||
                           livePoints > s.points.size() || !incremental;
        liveTarget->BeginDraw();
        liveTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        if (reset) {
            liveTarget->Clear(D2D1::ColorF(0, 0, 0, 0));
            livePoints = 0;
            liveBounds = {1e30, 1e30, -1e30, -1e30};
        }
        // Extend bounds with new samples only; a long active stroke must not
        // rescan its entire point array on every display frame.
        if (s.points.size() > livePoints) {
            liveBoundsPointsVisited += s.points.size() - livePoints;
            const auto added = partBounds(s, livePoints, s.points.size());
            liveBounds = {std::min(liveBounds.l, added.l), std::min(liveBounds.t, added.t),
                          std::max(liveBounds.r, added.r), std::max(liveBounds.b, added.b)};
        }
        const auto area = D2D1::RectF(float(std::max(paperLeft(), left)), float(std::max(header(), top)),
                                      float(std::min(paperRight(), left + session->pages[page].w * scale)),
                                      float(std::min(height(), top + session->pages[page].h * scale)));
        liveTarget->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        liveTarget->SetTransform(D2D1::Matrix3x2F(float(scale), 0, 0, float(scale), float(left), float(top)));
        const auto c = s.color;
        liveBrush->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f));
        if (incremental) {
            if (s.points.size() > livePoints) {
                size_t begin = livePoints ? livePoints - 1 : 0;
                while (begin < s.points.size()) {
                    const size_t end = std::min(begin + 25, s.points.size());
                    auto geometry = pathGeometry(s, begin, end);
                    if (geometry)
                        liveTarget->FillGeometry(geometry.Get(), liveBrush.Get());
                    if (end == s.points.size())
                        break;
                    begin = end - 1;
                }
            }
        } else if (s.kind == Kind::Ink || s.kind == Kind::Marker)
            inkPath(liveTarget.Get(), liveBrush.Get(), s);
        else
            strokeShape(liveTarget.Get(), liveBrush.Get(), s);
        liveTarget->SetTransform(D2D1::Matrix3x2F::Identity());
        liveTarget->PopAxisAlignedClip();
        ComPtr<ID2D1Bitmap> bitmap;
        if (SUCCEEDED(liveTarget->EndDraw()) && SUCCEEDED(liveTarget->GetBitmap(&bitmap))) {
            const auto b = incremental ? liveBounds : bounds(s);
            const auto visible = D2D1::RectF(float(std::max(double(area.left), left + b.l * scale - 2)),
                                             float(std::max(double(area.top), top + b.t * scale - 2)),
                                             float(std::min(double(area.right), left + b.r * scale + 2)),
                                             float(std::min(double(area.bottom), top + b.b * scale + 2)));
            if (visible.right > visible.left && visible.bottom > visible.top)
                target->DrawBitmap(bitmap.Get(), visible, c.a / 255.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                                   visible);
            liveValid = true;
            liveStroke = s.id;
            livePoints = s.points.size();
            liveKey = key;
        } else {
            liveBrush.Reset();
            liveTarget.Reset();
            liveValid = false;
            drawStroke(s, left, top, scale, false);
        }
    }
    void paint() {
        RuntimeStage stage(RuntimeThread::Ui, "ui.paint");
        if (presentationPaused()) {
            ValidateRect(window, nullptr);
            return;
        }
        const double paintStart = inputTime();
        ++paints;
        geometryPointsBuilt = inkRebuilds = liveBoundsPointsVisited = 0;
        inkTiles.beginFrame();
        PAINTSTRUCT ps{};
        { RuntimeStage begin(RuntimeThread::Ui, "gdi.BeginPaint"); BeginPaint(window, &ps); }
        if (!graphics()) {
            RuntimeStage fallback(RuntimeThread::Ui, "gdi.graphics-failure-message");
            const wchar_t message[] = L"图形资源暂时不可用。笔记仍保留在内存中，可按 Ctrl+S 保存 PDF，然后尝试调整窗口。";
            SetBkMode(ps.hdc, TRANSPARENT);
            DrawTextW(ps.hdc, message, -1, &ps.rcPaint, DT_LEFT | DT_WORDBREAK);
            EndPaint(window, &ps);
            return;
        }
        { RuntimeStage begin(RuntimeThread::Ui, "d2d.hwnd.BeginDraw"); target->BeginDraw(); }
        target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        target->SetTransform(D2D1::Matrix3x2F::Identity());
        target->Clear(D2D1::ColorF(dark ? .13f : .945f, dark ? .14f : .95f, dark ? .16f : .96f));
        auto *s = doc();
        const bool supersample =
            s && !s->loading && !s->hidden &&
            (!s->history.current().empty() || gesture == Gesture::Draw || gesture == Gesture::Move) &&
            inkGraphics();
        const InkKey key = s && !s->loading ? currentInkKey() : InkKey{};
        const bool repaintInk = supersample && (!inkValid || inkKey != key);

        if (repaintInk) {
            ++inkRebuilds;
            inkTarget->BeginDraw();
            inkTarget->SetTransform(D2D1::Matrix3x2F::Identity());
            inkTarget->Clear(D2D1::ColorF(0, 0, 0, 0));
            inkTarget->PushAxisAlignedClip(
                D2D1::RectF(float(paperLeft()), float(header()), float(paperRight()), float(height())),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        }
        target->PushAxisAlignedClip(D2D1::RectF(0, float(header()), float(width()), float(height())),
                                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (s && !s->loading) {
            target->PushAxisAlignedClip(
                D2D1::RectF(float(paperLeft()), float(header()), float(paperRight()), float(height())),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            const auto &strokes = gesture == Gesture::Erase ? erased : s->history.current();
            for (int i = firstPageAt(s->scroll); i < int(s->pages.size()); ++i) {
                double top = header() + topOf(i) - s->scroll, left = pageLeft(i),
                       w = s->shown(i).w * s->scale, h = s->shown(i).h * s->scale;
                if (top > height()) break;
                if (top + h < header()) continue;
                rect(D2D1::RectF(float(left + 2), float(top + 3), float(left + w + 2), float(top + h + 3)),
                     {0, 0, 0, 18}, 1);
                auto area = D2D1::RectF(float(left), float(top), float(left + w), float(top + h));
                rect(area, {255, 255, 255, 255});
                target->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                const auto matrix = pageTransform(s->rotation, area);
                target->SetTransform(matrix);
                auto found = s->cache.find(i);
                if (found != s->cache.end()) {
                    auto &c = found->second;
                    if (!c.gpu) {
                        auto props = D2D1::BitmapProperties(
                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
                        target->CreateBitmap(D2D1::SizeU(c.cpu.width, c.cpu.height), c.cpu.pixels.data(),
                                             c.cpu.width * 4, props, &c.gpu);
                    }
                    if (c.gpu)
                        target->DrawBitmap(c.gpu.Get(), baseArea(s->rotation, area));
                } else
                    text(
                        L"正在渲染…",
                        D2D1::RectF(float(left + 24), float(top + 24), float(left + w - 24), float(top + 55)),
                        {150, 155, 165, 255});
                const auto highlight = [&](const std::vector<Bounds> &boxes, Color c) {
                    for (const auto &b : boxes)
                        rect(D2D1::RectF(float(left + b.l * s->scale), float(top + b.t * s->scale),
                                         float(left + b.r * s->scale), float(top + b.b * s->scale)), c);
                };
                if (searchVisible)
                    for (size_t m = 0; m < s->matches.size(); ++m)
                        if (s->matches[m].page == i)
                            highlight(s->matches[m].boxes, int(m) == s->searchIndex ? Color{255, 145, 25, 140}
                                                                                   : Color{255, 220, 30, 95});
                if (s->selects(i) && s->textCache.contains(i)) {
                    auto [a, z] = selectionRange(*s, i);
                    if (z >= a) highlight(textBoxes(*s->textCache.at(i), a, z), {45, 125, 235, 95});
                }
                if (repaintInk) {
                    inkTarget->PushAxisAlignedClip(area, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    inkTarget->SetTransform(matrix);
                }
                if (!s->hidden) {
                    if (supersample && repaintInk && !s->rotation)
                        inkTiles.paint(inkTarget.Get(), s->id, i, key.revision, key.erasing, key.moving,
                                       strokes, left, top, s->scale, s->pages[i],
                                       D2D1::RectF(float(paperLeft()), float(header()), float(paperRight()),
                                                    float(height())),
                                       [&](ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b, const Stroke &stroke, double x, double y,
                                           double scale, const Bounds *clip) {
                                           vectorStroke(rt, b, stroke, x, y, scale, clip);
                                       });
                    else if (!supersample || repaintInk)
                        for (size_t index = 0; index < strokes.size(); ++index) {
                            const auto &st = strokes[index];
                            if (st.page == i) {
                                if (gesture == Gesture::Move && selected && st.id == *selected)
                                    continue;
                                drawStroke(st, left, top, s->scale, supersample);
                            }
                        }
                    if (!supersample && (gesture == Gesture::Draw || gesture == Gesture::Move) &&
                        workingStroke.page == i) {
                        drawStroke(workingStroke, left, top, s->scale, supersample);
                    }
                }
                if (selected && !s->hidden) {
                    const Stroke *chosen = nullptr;
                    if (gesture == Gesture::Move)
                        chosen = &workingStroke;
                    else
                        for (const auto &st : strokes)
                            if (st.id == *selected)
                                chosen = &st;
                    if (chosen && chosen->page == i) {
                        auto b = bounds(*chosen);
                        color({21, 101, 192, 255});
                        target->DrawRectangle(
                            D2D1::RectF(float(left + b.l * s->scale - 4), float(top + b.t * s->scale - 4),
                                        float(left + b.r * s->scale + 4), float(top + b.b * s->scale + 4)),
                            brush.Get(), 1);
                    }
                }
                if (repaintInk) {
                    inkTarget->SetTransform(D2D1::Matrix3x2F::Identity());
                    inkTarget->PopAxisAlignedClip();
                }
                target->SetTransform(D2D1::Matrix3x2F::Identity());
                target->PopAxisAlignedClip();
                if (dark)
                    rect(area, {15, 20, 27, 55});
            }
            target->PopAxisAlignedClip();
        } else if (s)
            centeredText(
                L"正在打开 PDF…",
                D2D1::RectF(40, float(height() / 2 - 14), float(width() - 40), float(height() / 2 + 24)),
                Theme::muted);
        else
            paintHome();
        if (supersample) {
            HRESULT inkResult = S_OK;
            if (repaintInk) {
                inkTarget->PopAxisAlignedClip();
                { RuntimeStage end(RuntimeThread::Ui, "d2d.ink.EndDraw"); inkResult = inkTarget->EndDraw(); }
                if (SUCCEEDED(inkResult)) {
                    inkKey = key;
                    inkValid = true;
                }
            }
            ComPtr<ID2D1Bitmap> bitmap;
            if (SUCCEEDED(inkResult) && SUCCEEDED(inkTarget->GetBitmap(&bitmap))) {
                target->DrawBitmap(bitmap.Get(), D2D1::RectF(0, 0, float(width()), float(height())), 1,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                inkBrush.Reset();
                inkTarget.Reset();
                inkUnavailable = true;
                inkValid = false;
                invalidate();
            }
            if ((gesture == Gesture::Draw || gesture == Gesture::Move) && !s->hidden)
                paintWorkingInk(key);
        }
        auto tb = toolbar();
        paintSidebar();
        paintRail();
        const int shadow = gesture == Gesture::Toolbar ? 24 : 12;
        for (int spread = 5; spread >= 1; --spread)
            rect(
                D2D1::RectF(tb.left - spread, tb.top - spread + 3, tb.right + spread, tb.bottom + spread + 3),
                {40, 52, 75, uint8_t(shadow / 5)}, 22 + float(spread));
        rect(tb, {255, 255, 255, 255}, 22);
        if (toolbarDraggable) {
            rect(D2D1::RectF(tb.left + 21, tb.top + 10, tb.right - 21, tb.top + 13),
                 gesture == Gesture::Toolbar ? Color{110, 130, 160, 255} : Color{200, 207, 218, 255}, 1.5f);
        }
        target->PushAxisAlignedClip(
            D2D1::RectF(tb.left, tb.top + float(toolsTop() - 2), tb.right, tb.bottom - 6),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int i = 0; i < 10; ++i) {
            float y = tb.top + float(toolsTop()) + float(i * 46 + (i >= 6 ? 12 : 0) - panelScroll);
            auto r = D2D1::RectF(tb.left + 6, y, tb.right - 6, y + 42);
            const Color glyphColor =
                (i == 1 || i == 2 || i == 4 || i == 5) ? colors[i] : Color{85, 94, 113, 255};
            if (i == tool)
                rect(r, tintSurface(glyphColor), 15);
            else if (i == hoverControl)
                rect(r, {244, 246, 250, 255}, 15);
            if (i == 6) {
                color({225, 228, 233, 255});
                target->DrawLine(D2D1::Point2F(tb.left + 10, y - 7), D2D1::Point2F(tb.right - 10, y - 7),
                                 brush.Get());
            }
            const auto glyphBox = D2D1::RectF(tb.left + 18, y + 9, tb.left + 42, y + 33);
            D2D1_MATRIX_3X2_F previousTransform;
            target->GetTransform(&previousTransform);
            target->SetTransform(toolbarIconTransform() * previousTransform);
            const int glyph = toolbarGlyph(i);
            if (glyph == 14 || !icons.draw(target.Get(), glyph, glyphBox, glyphColor))
                toolGlyph(target.Get(), brush.Get(), roundStyle.Get(), glyph, glyphBox, glyphColor);
            if (i == tool && configurableTool(i)) {
                icons.draw(target.Get(), 12, D2D1::RectF(r.left - 2, y + 26, r.left + 14, y + 42),
                           glyphColor);
            }
            target->SetTransform(previousTransform);
        }
        target->PopAxisAlignedClip();
        target->PopAxisAlignedClip();
        if (header()) {
            rect(D2D1::RectF(0, 0, float(width()), 40), {252, 253, 255, 255});
            rect(D2D1::RectF(8, 5, 42, 35),
                 hoverControl == 24 || (panel && panelKind == PanelKind::Functions)
                     ? Color{230, 235, 245, 255}
                     : Theme::inset,
                 10);
            color(Theme::text);
            for (float y : {15.f, 20.f, 25.f})
                target->DrawLine(D2D1::Point2F(18, y), D2D1::Point2F(32, y), brush.Get(), 1.5f,
                                 roundStyle.Get());
            if (s) paintReaderButton(0);
            rect(D2D1::RectF(float(fileLeft()), 5, float(fileEdge()), 35),
                 mergeSource ? Color{207, 225, 255, 255} :
                 hoverControl == 20 || (panel && panelKind == PanelKind::Files) ? Color{230, 235, 245, 255}
                                                                                : Theme::inset,
                 11);
            icons.logo(target.Get(), D2D1::RectF(float(fileLeft() + 8), 10, float(fileLeft() + 28), 30));
            text(s ? s->path.filename().wstring() : L"未打开文档",
                 D2D1::RectF(float(fileLeft() + 36), 10, float(fileEdge() - 38), 32));
            color({130, 140, 158, 255});
            target->DrawLine(D2D1::Point2F(float(fileEdge() - 23), 18),
                             D2D1::Point2F(float(fileEdge() - 19), 22), brush.Get(), 1.4f, roundStyle.Get());
            target->DrawLine(D2D1::Point2F(float(fileEdge() - 19), 22),
                             D2D1::Point2F(float(fileEdge() - 15), 18), brush.Get(), 1.4f, roundStyle.Get());
            if (s && s->history.dirty()) {
                color({103, 139, 205, 255});
                target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(float(fileEdge() - 30), 20), 2.5f, 2.5f),
                                    brush.Get());
            }
            const auto nav = navigation();
            // Child EDIT backgrounds use exactly the same color as these rounded capsules.
            rect(nav, {244, 246, 250, 255}, 12);
            rect(D2D1::RectF(nav.left + 131, 12, nav.left + 132, 28), {217, 224, 233, 255}, .5f);
            text(s && !s->loading ? L"/ " + std::to_wstring(s->pages.size()) : L"/ —",
                 D2D1::RectF(nav.left + 64, 11, nav.left + 126, 33), {113, 123, 142, 255}, true);
            if (hoverControl >= 21 && hoverControl <= 23)
                rect(D2D1::RectF(float(width() - (24 - hoverControl) * 46), 5,
                                 float(width() - (23 - hoverControl) * 46), 35),
                     hoverControl == 23 ? Color{255, 231, 233, 255} : Color{239, 242, 248, 255}, 10);
            const WindowGlyph windowGlyphs[] = {
                WindowGlyph::Minimize, IsZoomed(window) ? WindowGlyph::Restore : WindowGlyph::Maximize,
                WindowGlyph::Close};
            for (int i = 0; i < 3; ++i) {
                const float center = float(width() - 115 + i * 46);
                windowGlyph(target.Get(), brush.Get(), roundStyle.Get(), windowGlyphs[i],
                            D2D1::RectF(center - 8, 12, center + 8, 28),
                            i == 2 && hoverControl == 23 ? Color{203, 67, 82, 255} : Theme::text);
            }
        }
        if (!notice.empty())
            text(notice, D2D1::RectF(40, float(height() - 29), float(width() - 130), float(height() - 5)),
                 {95, 105, 120, 255}, true);
        paintSearch();
        paintTransientUI();
        paintClosePrompt();
        HRESULT hr{};
        { RuntimeStage end(RuntimeThread::Ui, "d2d.hwnd.EndDraw"); hr = target->EndDraw(); }
        if (FAILED(hr)) runtimeEvent(RuntimeThread::Ui, "d2d.hwnd.EndDraw.failed", hr);
        if (hr == D2DERR_RECREATE_TARGET)
            releaseGraphics();
        { RuntimeStage end(RuntimeThread::Ui, "gdi.EndPaint"); EndPaint(window, &ps); }
        lastPaintMilliseconds = (inputTime() - paintStart) * 1000;
        nextInkPresent = inputTime() + std::clamp(lastPaintMilliseconds / 2000, .016, .05);
    }
    std::filesystem::path dialog(bool save) {
        wchar_t filename[32768]{};
        OPENFILENAMEW o{};
        o.lStructSize = sizeof(o);
        o.hwndOwner = window;
        o.lpstrFilter = L"PDF 文档 (*.pdf)\0*.pdf\0\0";
        o.lpstrFile = filename;
        o.nMaxFile = 32768;
        o.lpstrDefExt = L"pdf";
        o.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
                  (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
        return (save ? GetSaveFileNameW(&o) : GetOpenFileNameW(&o)) ? std::filesystem::path(filename)
                                                                    : std::filesystem::path{};
    }
    void open(const std::filesystem::path &file, bool fromRecent = false) {
        stopInertia();
        if (file.empty())
            return;
        closePanel();
        auto full = std::filesystem::absolute(file);
        for (auto *owner : windows)
            for (size_t i = 0; i < owner->sessions.size(); ++i) {
                std::error_code identityError;
                if (owner->sessions[i].path == full ||
                    std::filesystem::equivalent(owner->sessions[i].path, full, identityError)) {
                    owner->activate(int(i));
                    lastActive = owner;
                    if (!smoke) {
                        if (IsIconic(owner->window))
                            ShowWindow(owner->window, SW_RESTORE);
                        SetForegroundWindow(owner->window);
                    }
                    return;
                }
            }
        finishGesture();
        closeSearch();
        if (auto *previous = doc()) {
            cancelPreview(*previous);
            previous->reader.linkTicket = 0;
        }
        Session s;
        s.id = nextDocument++;
        s.path = full;
        s.fromRecent = fromRecent;
        s.history.reset({});
        sessions.push_back(std::move(s));
        active = int(sessions.size() - 1);
        notice = L"正在打开…";
        engine->open(doc()->id, full);
        layout();
    }
    void activate(int i) {
        if (i < 0 || i >= int(sessions.size()))
            return;
        finishGesture();
        stopInertia();
        rememberView();
        closePanel();
        closeSearch();
        if (auto *previous = doc(); previous && active != i) {
            cancelPreview(*previous);
            previous->reader.linkTicket = 0;
            engine->cancelRender(previous->id);
            previous->pending = -1;
            previous->pendingTicket = 0;
        }
        active = i;
        if (!sessions[i].loading)
            rememberRecent(sessions[i].path);
        selected.reset();
        notice = L"";
        layout();
    }
    void outputDocument(bool printing) {
        auto *s = doc();
        if (!s || s->loading || s->saving || s->closing || s->outputBusy) return;
        finishGesture();
        stopInertia();
        uint64_t id = s->id;
        if (printing) {
            if (!s->printAllowed) {
                showToast(L"此 PDF 不允许打印", true);
                return;
            }
            auto request = requestPrint(window, s->path.filename().wstring(), int(s->pages.size()), s->page,
                                        s->rotation, !s->hidden);
            s = doc(); // Common dialogs dispatch messages, including document opens.
            if (!request || !s || s->id != id) return;
            s->outputBusy = true;
            engine->print(id, s->history.current(), std::move(*request));
            showToast(L"正在准备打印…");
        } else {
            auto out = dialog(true);
            s = doc();
            if (out.empty() || !s || s->id != id) return;
            for (auto *owner : windows)
                for (const auto &other : owner->sessions) {
                    std::error_code ec;
                    if (out == other.path || std::filesystem::equivalent(other.path, out, ec)) {
                        showToast(L"请为无批注副本选择其他文件名", true);
                        return;
                    }
                }
            s->outputBusy = true;
            engine->exportClean(id, out);
            showToast(L"正在导出无批注副本…");
        }
    }
    void save(bool as = false) {
        auto *s = doc();
        if (!s || s->loading || s->saving || s->outputBusy)
            return;
        finishGesture();
        auto id = s->id;
        auto out = as ? dialog(true) : std::filesystem::path{};
        s = doc();
        if (!s || s->id != id || (as && out.empty()))
            return;
        if (as)
            for (auto *owner : windows)
              for (const auto &other : owner->sessions) {
                std::error_code ec;
                if (other.id != s->id && std::filesystem::equivalent(other.path, out, ec)) {
                    MessageBoxW(window, L"目标 PDF 已在另一个文件会话中打开，请先关闭该文件或选择其他路径。",
                                L"另存为", MB_OK | MB_ICONINFORMATION);
                    return;
                }
            }
        s->saving = true;
        notice = L"正在安全保存…";
        engine->save(s->id, s->history.current(), s->history.fingerprint(), out);
        invalidate();
    }
    bool closeDocument(int index, bool discard = false) {
        if (index < 0 || index >= int(sessions.size()))
            return true;
        activate(index);
        auto *s = doc();
        if (s->outputBusy) {
            showToast(L"请等待打印或导出完成", true);
            return false;
        }
        if (s->saving) {
            notice = L"正在保存，完成后即可关闭。";
            invalidate();
            return false;
        }
        if (s->history.dirty() && !discard) {
            showClosePrompt(s->id);
            return false;
        }
        auto id = s->id;
        rememberView();
        if (storage && !s->loading && !s->preserveRecovery)
            storage->erase(s->path);
        engine->close(id);
        inkTiles.forget(id);
        sessions.erase(sessions.begin() + index);
        active = sessions.empty() ? -1 : std::min(index, int(sessions.size() - 1));
        selected.reset();
        shapes.clear();
        layout();
        return true;
    }
    void closeWindow() {
        if (closePrompt)
            return;
        finishGesture();
        quitting = true;
        while (!sessions.empty())
            if (!closeDocument(int(sessions.size() - 1))) {
                if (!closePrompt && doc() && !doc()->closing)
                    quitting = false;
                return;
            }
        // An accepted shell-open request must not disappear with the last window.
        if (windows.size() == 1 && pendingOpenRequests) {
            quitting = false;
            return;
        }
        DestroyWindow(window);
    }
    void fileMenu() {
        openPopup(PanelKind::Files);
    }
    void beginTitlePress(POINT screen) {
        titleWasFilesOpen = panel && panelKind == PanelKind::Files;
        closePanel();
        stopInertia();
        titlePressStart = screen;
        titlePressed = true;
        SetCapture(window);
    }
    void cancelTitlePress() {
        if (!titlePressed)
            return;
        titlePressed = false;
        if (GetCapture() == window)
            ReleaseCapture();
    }
    bool moveTitlePress(POINT screen) {
        if (!titlePressed || fullscreen)
            return false;
        if (std::abs(screen.x - titlePressStart.x) < GetSystemMetricsForDpi(SM_CXDRAG, GetDpiForWindow(window)) &&
            std::abs(screen.y - titlePressStart.y) < GetSystemMetricsForDpi(SM_CYDRAG, GetDpiForWindow(window)))
            return false;
        cancelTitlePress();
        return true;
    }
    bool endTitlePress(POINT screen) {
        if (!titlePressed)
            return false;
        cancelTitlePress();
        if (!titleWasFilesOpen && fileAreaContains(screen))
            fileMenu();
        return true;
    }
    void beginFileDrag(double x, double y, POINT screen, UINT pointer = 0) {
        const int hit = menuHit(x, y);
        if (panelKind != PanelKind::Files || hit < 0 || menuRows[size_t(hit)].command < 1000) {
            panelInput(x, y);
            return;
        }
        fileDragCommand = menuRows[size_t(hit)].command;
        fileDragStart = screen;
        fileDragMoved = false;
        fileDragPointer = pointer;
        if (!pointer)
            SetCapture(panel);
    }
    bool moveFileDrag(POINT screen) {
        if (!fileDragCommand)
            return false;
        if (std::abs(screen.x - fileDragStart.x) >= GetSystemMetricsForDpi(SM_CXDRAG, GetDpiForWindow(window)) ||
            std::abs(screen.y - fileDragStart.y) >= GetSystemMetricsForDpi(SM_CYDRAG, GetDpiForWindow(window)))
            fileDragMoved = true;
        RECT box{};
        GetWindowRect(panel, &box);
        if (!fileDragMoved || PtInRect(&box, screen))
            return true;
        const int index = fileDragCommand - 1000;
        const bool pointer = fileDragPointer != 0;
        fileDragCommand = 0;
        fileDragPointer = 0;
        if (GetCapture() == panel)
            ReleaseCapture();
        if (auto *child = detachDocument(index, &screen); child && !smoke && !pointer)
            // Let Windows move the new window; no polling timer or PDF work per mouse event.
            SendMessageW(child->window, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(screen.x, screen.y));
        return true;
    }
    bool endFileDrag(POINT screen) {
        if (!fileDragCommand)
            return false;
        const int command = fileDragCommand;
        const bool moved = fileDragMoved;
        fileDragCommand = 0;
        fileDragPointer = 0;
        if (GetCapture() == panel)
            ReleaseCapture();
        ScreenToClient(panel, &screen);
        const int hit = menuHit(screen.x / dpi(), screen.y / dpi());
        if (!moved && hit >= 0 && menuRows[size_t(hit)].command == command)
            runCommand(command);
        return true;
    }
    void functionsMenu() {
        openPopup(PanelKind::Functions);
    }
    bool windowLifecycleCheck() {
        std::ofstream report("window-lifecycle-results.txt");
        bool ok = true;
        const auto check = [&](const char *name, bool passed) {
            report << name << ": " << passed << std::endl; ok = passed && ok;
        };
        Session s; s.id = nextDocument++; s.pages = {{595, 842}}; s.loading = false;
        sessions.push_back(std::move(s)); active = 0;
        // Preserve a partial stroke on interruption, then clear all temporary
        // navigation/eraser/contact state without changing the selected tool.
        for (UINT message : {WM_KILLFOCUS, WM_CAPTURECHANGED, WM_POINTERCAPTURECHANGED, WM_CANCELMODE, WM_ACTIVATEAPP}) {
            tool = 1; spacePanHeld = penTemporaryEraser = middlePan = mouseContact = true;
            gesture = Gesture::Draw; gesturePage = 0;
            workingStroke = {nextStroke++, 0, Kind::Ink, {21, 101, 192, 255}, 2, {{150, 150, 2}, {240, 150, 2}}};
            const auto before = doc()->history.current().size();
            SendMessageW(window, message, 0, 0);
            check("interruption-preserves-samples-and-releases-tools", doc()->history.current().size() == before + 1 &&
                  gesture == Gesture::None && !mouseContact && !middlePan && !spacePanHeld && !penTemporaryEraser &&
                  !driverPanActive && !penContact.active() && tool == 1);
        }
        paint();
        const auto savedTarget = target.Get();
        const auto count = paints;
        SendMessageW(window, WM_SIZE, SIZE_MINIMIZED, 0);
        invalidate(); paint(); presentInkIfDue();
        check("minimized-keeps-target-without-zero-resize-or-present", target.Get() == savedTarget && paints == count && presentationPaused());
        RECT client{}; GetClientRect(window, &client);
        SendMessageW(window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(client.right, client.bottom));
        paint();
        check("restored-paints-and-retains-history", !presentationPaused() && paints > count && doc()->history.current().size() == 5);
        ShowWindow(window, SW_MAXIMIZE);
        std::vector<MONITORINFO> monitors;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
            MONITORINFO m{sizeof(m)}; GetMonitorInfoW(h, &m);
            reinterpret_cast<std::vector<MONITORINFO> *>(p)->push_back(m); return TRUE;
        }, reinterpret_cast<LPARAM>(&monitors));
        for (const auto &m : monitors) {
            NCCALCSIZE_PARAMS params{};
            params.rgrc[0] = m.rcWork;
            // The HWND stays on its old screen; only the proposed rect moves.
            SendMessageW(window, WM_NCCALCSIZE, TRUE, reinterpret_cast<LPARAM>(&params));
            check("maximized-client-uses-proposed-monitor", EqualRect(&params.rgrc[0], &m.rcWork));
        }
        ShowWindow(window, SW_HIDE);
        sessions.clear(); active = -1;
        return ok;
    }
    bool displayLifecycleCheck(bool pdfMode) {
        std::ofstream report("display-lifecycle-results.txt");
        writeDisplayEnvironment(report);
        std::vector<MONITORINFOEXW> monitors;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM p) -> BOOL {
            MONITORINFOEXW m{}; m.cbSize = sizeof(m);
            if (GetMonitorInfoW(h, &m)) reinterpret_cast<std::vector<MONITORINFOEXW> *>(p)->push_back(m);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&monitors));
        const auto pump = [&] {
            const auto until = GetTickCount64() + 150;
            do {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg); DispatchMessageW(&msg);
                }
                Sleep(5);
            } while (GetTickCount64() < until);
        };
        const auto fixtureDirectory = std::filesystem::current_path() /
            ("display-fixtures-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
        if (pdfMode) {
            // Test mode skipped all personal settings/recovery initialization.
            // Only generated PDFs and this isolated storage instance are used.
            storage = std::make_shared<Storage>(fixtureDirectory / "recovery");
            smoke = false;
        }
        bool ok = monitors.size() >= 2;
        const std::vector<Stroke> ink{{1, 0, Kind::Ink, {21, 101, 192, 255}, 2,
                                      {{150, 150, 2}, {240, 150, 2}}}};
        for (int content = 0; content < 3; ++content) {
            for (const auto &s : sessions) engine->close(s.id);
            sessions.clear(); active = 0;
            for (int i = 0; i < 2; ++i) {
                Session s;
                s.id = nextDocument++; s.pages = {{595, 842}, {595, 842}};
                s.loading = s.fit = false;
                s.history.reset((content == 1 && i == 0) || (content == 2 && i == 1) ? ink : std::vector<Stroke>{});
                if (pdfMode) {
                    s.path = fixtureDirectory / ("fixture-" + std::to_string(content) + "-" + std::to_string(i) + ".pdf");
                    const std::vector<std::string> objects{
                        "<< /Type /Catalog /Pages 2 0 R >>", "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
                        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << >> /Contents 4 0 R >>",
                        "<< /Length 0 >>\nstream\n\nendstream"};
                    std::ostringstream pdf; pdf << "%PDF-1.7\n";
                    std::vector<size_t> offsets{0};
                    for (size_t n = 0; n < objects.size(); ++n) {
                        offsets.push_back(size_t(pdf.tellp()));
                        pdf << n + 1 << " 0 obj\n" << objects[n] << "\nendobj\n";
                    }
                    const auto xref = pdf.tellp();
                    pdf << "xref\n0 5\n0000000000 65535 f \n";
                    for (size_t n = 1; n < offsets.size(); ++n) pdf << std::setw(10) << std::setfill('0') << offsets[n] << " 00000 n \n";
                    pdf << "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" << xref << "\n%%EOF\n";
                    std::ofstream file(s.path, std::ios::binary); file << pdf.str(); file.close();
                    s.loading = true;
                }
                sessions.push_back(std::move(s));
                if (pdfMode) engine->open(sessions.back().id, sessions.back().path);
            }
            if (pdfMode) {
                for (int wait = 0; wait < 30 && sessions.size() == 2 && (sessions[0].loading || sessions[1].loading); ++wait) pump();
                if (sessions.size() != 2 || sessions[0].loading || sessions[1].loading) {
                    report << "FAIL fixture PDF open" << std::endl; return false;
                }
                for (int i = 0; i < 2; ++i) {
                    sessions[i].history.reset({});
                    if ((content == 1 && i == 0) || (content == 2 && i == 1)) sessions[i].history.commit(ink);
                    sessions[i].fit = false;
                    recoverLater(sessions[i]);
                }
                active = 0;
            }
            for (size_t m = 0; m < monitors.size(); ++m) for (int maximized = 0; maximized < 2; ++maximized) {
                ShowWindow(window, SW_RESTORE);
                const auto r = monitors[m].rcWork;
                report << "BEGIN content=" << content << " monitor=" << m << " maximized=" << maximized << std::endl;
                SetWindowPos(window, HWND_TOP, r.left + 60, r.top + 60, 1000, 700, SWP_NOACTIVATE);
                if (maximized) ShowWindow(window, SW_MAXIMIZE);
                pump();
                for (int round = 0; round < 2; ++round) {
                    if (maximized) ShowWindow(window, SW_MAXIMIZE);
                    report << "MINIMIZE round=" << round << " dpi=" << GetDpiForWindow(window) << std::endl;
                    traceWindow("test.before-minimize", window, round);
                    ShowWindow(window, SW_MINIMIZE);
                    const auto minPaints = paints;
                    invalidate(); presentInkIfDue();
                    pump();
                    const bool wasMinimized = IsIconic(window);
                    const bool noPresent = paints == minPaints;
                    report << "MINIMIZED no_present=" << noPresent << std::endl;
                    report << "RESTORE" << std::endl;
                    const auto start = inputTime();
                    if (round == 0) ShowWindow(window, SW_RESTORE);
                    else PostMessageW(window, WM_SYSCOMMAND, SC_RESTORE, 0);
                    pump(); UpdateWindow(window);
                    const double ms = (inputTime() - start) * 1000;
                    RECT frame{}, client{};
                    GetWindowRect(window, &frame); GetClientRect(window, &client);
                    POINT origin{}; ClientToScreen(window, &origin);
                    MONITORINFO restored{sizeof(restored)};
                    GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &restored);
                    const auto work = restored.rcWork;
                    const bool geometry = origin.x >= frame.left && origin.y >= frame.top &&
                        origin.x + client.right <= frame.right && origin.y + client.bottom <= frame.bottom &&
                        (!IsZoomed(window) || (origin.x == work.left && origin.y == work.top &&
                                              client.right == work.right - work.left && client.bottom == work.bottom - work.top));
                    report << "GEOMETRY pass=" << geometry << " zoomed=" << IsZoomed(window)
                           << " frame=" << frame.left << ',' << frame.top << ',' << frame.right << ',' << frame.bottom
                           << " client_origin=" << origin.x << ',' << origin.y
                           << " client_size=" << client.right << 'x' << client.bottom << std::endl;
                    const bool passed = noPresent && geometry && wasMinimized && !IsIconic(window) && sessions.size() == 2 &&
                        sessions[0].history.current().size() == size_t(content == 1) &&
                        sessions[1].history.current().size() == size_t(content == 2);
                    ok = passed && ok;
                    report << "END pass=" << passed << " restore_ms=" << ms << " paints=" << paints << std::endl;
                }
            }
        }
        report << "cross-screen-then-minimize covered by consecutive monitor placement; mixed DPI only if physically configured\n";
        if (pdfMode) {
            // Saving is deliberately issued while minimized, then polled via the
            // normal message loop. No UI wait on a worker future is introduced.
            auto &s = sessions[1];
            s.history.commit(ink);
            const auto expected = s.history.fingerprint();
            s.saving = true;
            ShowWindow(window, SW_MINIMIZE);
            engine->save(s.id, s.history.current(), expected);
            for (int wait = 0; wait < 30 && s.saving; ++wait) pump();
            const bool saved = !s.saving && !s.history.dirty();
            report << "BACKGROUND_SAVE " << saved << std::endl; ok = saved && ok;
            auto pending = ink; pending.front().id = nextStroke++;
            pending.front().points.back().x += 17;
            s.history.commit(pending);
            const auto writes = storage->recoveryWrites();
            recoverLater(s);
            for (int wait = 0; wait < 30 && storage->recoveryWrites() == writes; ++wait) pump();
            const auto recovered = storage->read(s.path);
            const bool recovery = recovered && recovered->strokes.size() == pending.size() &&
                recovered->strokes.front().id == pending.front().id && s.history.dirty();
            report << "BACKGROUND_RECOVERY " << recovery << std::endl; ok = recovery && ok;
            ShowWindow(window, SW_RESTORE); pump();
        }
        for (const auto &s : sessions) engine->close(s.id);
        sessions.clear(); active = -1;
        smoke = true;
        report << "RESULT " << ok << std::endl;
        return ok;
    }
    bool navigationCheck() {
        std::ofstream report("navigation-check-results.txt");
        bool ok = true;
        auto check = [&](const char *name, bool passed) { report << name << ": " << passed << std::endl; ok = passed && ok; };
        Session session;
        session.id = 900;
        session.path = L"navigation-test.pdf";
        session.pages = {{595, 842}, {595, 842}};
        session.loading = session.fit = false;
        session.scale = 2;
        session.scroll = session.horizontal = 200;
        session.history.reset({{1, 0, Kind::Ink, {21, 101, 192, 255}, 2, {{150, 150, 2}, {240, 150, 2}}}});
        sessions.push_back(std::move(session));
        active = 0;
        tool = 1;
        layout();
        inputToolMode.pen(tool);
        const double x = width() / 2, y = header() + 90;
        const auto history = doc()->history.fingerprint();
        const auto point = [&](double xx, double yy) { return MAKELPARAM(int(std::round(xx * dpi())), int(std::round(yy * dpi()))); };
        const auto resetView = [&] { stopInertia(); endDriverPan(); lastPenInput = -1e12;
                                    doc()->horizontal = doc()->scroll = 200; clampScroll(); };
        const auto settle = [&](double start) { for (int i = 1; i <= 20; ++i) animateScroll(start + i * .016); };
        SCROLLINFO nativeRange{sizeof(nativeRange), SIF_RANGE | SIF_PAGE | SIF_POS};
        RECT nativeClient{}, nativeWindow{};
        GetClientRect(window, &nativeClient);
        GetWindowRect(window, &nativeWindow);
        check("driver-can-discover-native-horizontal-range", GetScrollInfo(window, SB_HORZ, &nativeRange) &&
              (GetWindowLongPtrW(window, GWL_STYLE) & WS_HSCROLL) && nativeRange.nMax - int(nativeRange.nPage) + 1 > 0 &&
              std::abs(nativeRange.nPos / dpi() - doc()->horizontal) < 1);
        check("native-range-keeps-full-client-frame", nativeClient.right == nativeWindow.right - nativeWindow.left &&
              nativeClient.bottom == nativeWindow.bottom - nativeWindow.top);
        SendMessageW(window, WM_KEYDOWN, VK_SPACE, 0);
        report << "space-key-state: held=" << spacePanHeld << " ctrl=" << (GetKeyState(VK_CONTROL) < 0)
               << " alt=" << (GetKeyState(VK_MENU) < 0) << std::endl;
        SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, point(x, y));
        report << "space-down-state: gesture=" << int(gesture) << " tool=" << tool << " held=" << spacePanHeld
               << " close=" << closePrompt << " pen-contact=" << penContact.active() << std::endl;
        check("space-starts-pan-with-pen-selected", gesture == Gesture::Pan && tool == 1 && spacePanHeld);
        SendMessageW(window, WM_MOUSEMOVE, MK_LBUTTON, point(x - 60, y - 40));
        SendMessageW(window, WM_KEYUP, VK_SPACE, 0);
        check("space-release-does-not-draw-during-contact", !spacePanHeld && gesture == Gesture::Pan);
        SendMessageW(window, WM_LBUTTONUP, 0, point(x - 60, y - 40));
        check("space-drag-both-axes", std::abs(doc()->horizontal - 260) < 1 && std::abs(doc()->scroll - 240) < 1 &&
              gesture == Gesture::None && tool == 1 && doc()->history.fingerprint() == history);
        resetView();
        SendMessageW(window, WM_MBUTTONDOWN, MK_MBUTTON, point(x, y));
        SendMessageW(window, WM_MOUSEMOVE, MK_MBUTTON, point(x - 70, y - 30));
        SendMessageW(window, WM_MBUTTONUP, 0, point(x - 70, y - 30));
        check("middle-drag-both-axes", !middlePan && !mouseContact && std::abs(doc()->horizontal - 270) < 1 &&
              std::abs(doc()->scroll - 230) < 1 && tool == 1 && doc()->history.fingerprint() == history);
        resetView();
        tool = 0;
        down(4, y);
        check("side-blank-pan-uses-arrow-and-vertical-coarse-mode", gesture == Gesture::Pan && !preciseContactPan &&
              verticalContactPan && panCursor() == LoadCursorW(nullptr, IDC_ARROW));
        move(-46, y - 40);
        finishGesture();
        check("side-blank-drag-vertical-only", doc()->horizontal == 200 && doc()->scroll == 240);
        resetView();
        tool = 1;
        down(4, y);
        const double coarseTime = inputTime();
        momentum.begin(doc()->scroll, coarseTime - .04);
        move(-46, y - 80, .5, false, coarseTime - .02);
        finishGesture(true);
        check("side-blank-retains-vertical-inertia-only", momentum.active() && !horizontalMomentum.active());
        animateScroll(inputTime() + .016);
        check("side-blank-coast-cannot-drift-horizontally", doc()->horizontal == 200 && doc()->scroll > 280);
        resetView();
        scroll(.25, x, y, 10, true);
        settle(10);
        check("fractional-native-horizontal-wheel", std::abs(doc()->horizontal - 222.5) < .01 && doc()->scroll == 200 && !scrolling());
        resetView();
        POINT screen{int(x * dpi()), int(y * dpi())};
        ClientToScreen(window, &screen);
        const LPARAM screenPoint = MAKELPARAM(screen.x, screen.y);
        double start = inputTime();
        BYTE originalKeys[256]{};
        GetKeyboardState(originalKeys);
        BYTE keys[256];
        std::copy(std::begin(originalKeys), std::end(originalKeys), keys);
        keys[VK_CONTROL] = keys[VK_LCONTROL] = 0x80;
        SetKeyboardState(keys);
        SendMessageW(window, WM_KEYDOWN, VK_CONTROL, 0x1d0001);
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 60), screenPoint);
        check("ctrl-key-and-wheel-pinch-zoom", std::abs(doc()->scale - 2 * std::sqrt(1.1)) < 1e-8 &&
              !altWheelZoomed && !scrolling());
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(0, 60), screenPoint);
        check("ctrl-key-state-only-zooms", std::abs(doc()->scale - 2 * 1.1) < 1e-8 && !scrolling());
        keys[VK_CONTROL] = keys[VK_LCONTROL] = keys[VK_RCONTROL] = 0;
        SetKeyboardState(keys);
        SendMessageW(window, WM_KEYUP, VK_CONTROL, 0xc01d0001);
        const auto pinchScale = doc()->scale;
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, -60), screenPoint);
        check("pinch-with-wheel-flag-only-zooms", std::abs(doc()->scale - pinchScale / std::sqrt(1.1)) < 1e-8);
        setScale(2);
        resetView();
        start = inputTime();
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(MK_SHIFT, -120), screenPoint);
        settle(start);
        check("shift-wheel-horizontal-not-zoom", std::abs(doc()->horizontal - 290) < .01 &&
              doc()->scroll == 200 && doc()->scale == 2);
        SetKeyboardState(originalKeys);
        setScale(2);
        resetView();
        start = inputTime();
        SendMessageW(window, WM_HSCROLL, SB_LINERIGHT, 0);
        SendMessageW(window, WM_VSCROLL, SB_LINEDOWN, 0);
        SendMessageW(window, WM_HSCROLL, SB_ENDSCROLL, 0);
        settle(start);
        check("legacy-driver-scroll-both-axes", std::abs(doc()->horizontal - 236) < .01 && std::abs(doc()->scroll - 236) < .01);
        start = inputTime();
        SendMessageW(window, WM_HSCROLL, SB_LINELEFT, 0);
        SendMessageW(window, WM_VSCROLL, SB_LINEUP, 0);
        settle(start);
        check("legacy-driver-scroll-reverse", std::abs(doc()->horizontal - 200) < .01 && std::abs(doc()->scroll - 200) < .01);
        check("child-scroll-control-not-canvas", !legacyScroll(true, SB_LINERIGHT, 1));
        SendMessageW(window, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, int(240 * dpi())), 0);
        check("driver-native-horizontal-position", std::abs(doc()->horizontal - 240) < 1 &&
              std::abs(doc()->scroll - 200) < .01 && doc()->history.fingerprint() == history);
        resetView();
        GESTUREINFO pinch{sizeof(pinch)};
        pinch.dwID = GID_ZOOM;
        pinch.dwFlags = GF_BEGIN;
        pinch.dwInstanceID = 12;
        pinch.ullArguments = 100;
        pinch.ptsLocation = {SHORT(screen.x), SHORT(screen.y)};
        zoomGesture(pinch);
        check("pinch-begin-does-not-jump", doc()->scale == 2);
        const double anchorBeforeX = (doc()->horizontal + x - paperLeft()) / doc()->scale;
        const double anchorBeforeY = (doc()->scroll + y - header()) / doc()->scale;
        pinch.dwFlags = GF_END;
        pinch.ullArguments = 120;
        zoomGesture(pinch);
        check("native-pinch-zoom-anchor", std::abs(doc()->scale - 2.4) < 1e-8 && !pinchDistance &&
              std::abs((doc()->horizontal + x - paperLeft()) / doc()->scale - anchorBeforeX) < .01 &&
              std::abs((doc()->scroll + y - header()) / doc()->scale - anchorBeforeY) < .01);
        setScale(2);
        resetView();
        start = inputTime();
        SendMessageW(window, WM_MOUSEHWHEEL, MAKEWPARAM(0, -60), screenPoint);
        settle(start);
        check("touchpad-horizontal-direction", std::abs(doc()->horizontal - 155) < .01 && doc()->scroll == 200);
        resetView();
        start = inputTime();
        SendMessageW(window, WM_POINTERHWHEEL, MAKEWPARAM(99, 120), screenPoint);
        SendMessageW(window, WM_POINTERWHEEL, MAKEWPARAM(99, -120), screenPoint);
        settle(start);
        check("driver-pointer-wheels-both-axes", std::abs(doc()->horizontal - 290) < .01 && std::abs(doc()->scroll - 290) < .01);
        resetView();
        doc()->scroll = 0;
        scroll(1, x, y, 20);
        scroll(1, x, y, 20, true);
        settle(20);
        check("one-axis-edge-keeps-other-axis-moving", doc()->scroll == 0 && std::abs(doc()->horizontal - 290) < .01);
        resetView();
        const double oldScale = doc()->scale;
        const double available = width() - sidebarWidth() - 148;
        const double centerBefore = (doc()->horizontal + available / 2) / oldScale;
        scroll(.5, x, y, 30, false, true, true);
        const double zoomScale = oldScale * std::sqrt(1.1);
        check("alt-zoom-fractional-center-preserved", std::abs(doc()->scale - zoomScale) < 1e-8 &&
              std::abs((doc()->horizontal + available / 2) / doc()->scale - centerBefore) < 1e-8);
        SendMessageW(window, WM_SYSKEYUP, VK_MENU, 0);
        check("alt-release-clears-menu-suppression", !altWheelZoomed);
        setScale(2);
        resetView();
        tool = 1;
        auto pen = [&](UINT stamp, double xx, double yy, bool contact, bool middle) {
            POINTER_PEN_INFO sample{};
            sample.pointerInfo.pointerType = PT_PEN;
            sample.pointerInfo.pointerId = 77;
            sample.pointerInfo.dwTime = stamp;
            sample.pointerInfo.pointerFlags = POINTER_FLAG_INRANGE | (contact ? POINTER_FLAG_INCONTACT : 0) |
                                               (middle ? POINTER_FLAG_THIRDBUTTON : 0);
            sample.pointerInfo.ptPixelLocation = {int(xx * dpi()), int(yy * dpi())};
            ClientToScreen(window, &sample.pointerInfo.ptPixelLocation);
            sample.penFlags = PEN_FLAG_BARREL;
            sample.penMask = PEN_MASK_PRESSURE;
            sample.pressure = 512;
            return sample;
        };
        holdPan(true);
        penInput(WM_POINTERDOWN, pen(100, x, y, true, false));
        penInput(WM_POINTERUPDATE, pen(110, x - 50, y - 30, true, false));
        penInput(WM_POINTERUP, pen(120, x - 50, y - 30, false, false));
        holdPan(false);
        check("pen-space-pan-locks-horizontal-without-erasing", std::abs(doc()->horizontal - 250) < 1 &&
              doc()->scroll == 200 && !scrolling() && doc()->history.fingerprint() == history && tool == 1);
        resetView();
        penInput(WM_POINTERDOWN, pen(200, x, y, true, true));
        penInput(WM_POINTERUPDATE, pen(210, x - 40, y - 20, true, true));
        penInput(WM_POINTERUP, pen(220, x - 40, y - 20, false, true));
        check("pen-third-button-pan-locks-horizontal", std::abs(doc()->horizontal - 240) < 1 && doc()->scroll == 200 &&
              !scrolling() && doc()->history.fingerprint() == history && tool == 1);
        resetView();
        penInput(WM_POINTERDOWN, pen(230, x, y, true, true));
        penInput(WM_POINTERUPDATE, pen(240, x - 10, y - 60, true, true));
        penInput(WM_POINTERUPDATE, pen(250, x - 90, y - 60, true, true));
        penInput(WM_POINTERUP, pen(260, x - 90, y - 60, false, false));
        check("next-pen-drag-can-lock-vertical", doc()->horizontal == 200 && std::abs(doc()->scroll - 260) < 1 && !scrolling());
        const double stoppedScroll = doc()->scroll;
        settle(inputTime());
        check("pen-release-has-no-tail", doc()->scroll == stoppedScroll && !scrolling());
        resetView();
        beginPan(x, y, true);
        move(x - 40, y - 10, .5, false, 10);
        move(x - 40, y - 10, .5, false, 10.12);
        move(x - 40, y - 10, .5, false, 10.25);
        check("stationary-contact-rearms-axis", gesture == Gesture::Pan && contactPanAxis.axis() == 0 &&
              doc()->horizontal == 240 && doc()->scroll == 200);
        move(x - 40, y - 40, .5, false, 10.26);
        check("contact-pause-allows-horizontal-then-vertical", gesture == Gesture::Pan && contactPanAxis.axis() == 2 &&
              doc()->horizontal == 240 && doc()->scroll == 230 && !scrolling());
        finishGesture(true);
        resetView();
        driverPan(40, 0, 20);
        driverPan(0, 40, 20.1);
        driverPan(0, 30, 20.4);
        check("driver-pause-relocks-without-release-or-jump", driverPanActive && driverPanAxis.axis() == 2 &&
              doc()->horizontal == 240 && doc()->scroll == 230 && !scrolling());
        setScale(3);
        resetView();
        penInput(WM_POINTERDOWN, pen(261, x, y, true, true));
        penInput(WM_POINTERUPDATE, pen(262, x - 40, y - 10, true, true));
        penInput(WM_POINTERUP, pen(263, x - 40, y - 10, false, false));
        check("precision-displacement-independent-of-pdf-scale", std::abs(doc()->horizontal - 240) < 1 &&
              doc()->scroll == 200 && !scrolling());
        setScale(2);
        resetView();
        penInput(WM_POINTERDOWN, pen(270, x, y, true, true));
        penInput(WM_POINTERUPDATE, pen(280, x + 500, y + 10, true, true));
        penInput(WM_POINTERUPDATE, pen(290, x + 495, y + 50, true, true));
        penInput(WM_POINTERUP, pen(295, x + 495, y + 50, false, false));
        check("precision-edge-reverses-without-dead-travel", std::abs(doc()->horizontal - 5) < 1 && doc()->scroll == 200);
        resetView();
        penInput(WM_POINTERUPDATE, pen(296, x, y, false, false));
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(0, -8), screenPoint);
        check("driver-wheel-applies-immediately", doc()->horizontal == 200 && std::abs(doc()->scroll - 206) < .01 && !scrolling());
        SendMessageW(window, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, int(240 * dpi())), 0);
        check("driver-drag-keeps-first-axis", doc()->horizontal == 200 && std::abs(doc()->scroll - 206) < .01 && !scrolling());
        SendMessageW(window, WM_LBUTTONUP, 0, point(x, y));
        check("driver-release-unlocks-axis", !driverPanActive && !driverPanAxis.axis());
        SendMessageW(window, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, int(240 * dpi())), 0);
        SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(0, -8), screenPoint);
        SendMessageW(window, WM_HSCROLL, SB_ENDSCROLL, 0);
        check("driver-next-drag-horizontal-without-tail", std::abs(doc()->horizontal - 240) < 1 &&
              std::abs(doc()->scroll - 206) < .01 && !scrolling());
        SendMessageW(window, WM_LBUTTONUP, 0, point(x, y));
        resetView();
        penInput(WM_POINTERUPDATE, pen(297, x, y, false, false));
        for (int i = 0; i < 12; ++i) SendMessageW(window, WM_HSCROLL, SB_LINERIGHT, 0);
        check("pen-native-lines-use-single-pixel-steps", std::abs(doc()->horizontal - (200 + 12 / dpi())) < .01 &&
              doc()->scroll == 200 && !scrolling());
        resetView();
        penInput(WM_POINTERUPDATE, pen(298, x, y, false, false));
        for (int i = 1; i <= 8; ++i)
            SendMessageW(window, WM_HSCROLL, MAKEWPARAM(SB_THUMBPOSITION, int(200 * dpi()) + i), 0);
        check("absolute-driver-positions-do-not-double-count-dead-zone", std::abs(doc()->horizontal - (200 + 8 / dpi())) < .01 &&
              doc()->scroll == 200 && !scrolling());
        SendMessageW(window, WM_KILLFOCUS, 0, 0);
        check("focus-loss-clears-driver-axis", !driverPanActive && !driverPanAxis.axis());
        resetView();
        penInput(WM_POINTERDOWN, pen(300, x, y, true, false));
        check("plain-barrel-remains-eraser", gesture == Gesture::Erase && penTemporaryEraser);
        cancelGesture();
        auto drawing = pen(400, x, y, true, false);
        drawing.penFlags = 0;
        penInput(WM_POINTERDOWN, drawing);
        check("normal-pen-returns-to-writing", gesture == Gesture::Draw && !spacePanHeld);
        scroll(1, x, y, 40, true);
        check("wheel-does-not-interrupt-contact", gesture == Gesture::Draw && !scrolling() && doc()->horizontal == 200);
        cancelGesture();
        holdPan(true);
        SendMessageW(window, WM_KILLFOCUS, 0, 0);
        check("focus-loss-clears-space-pan", !spacePanHeld);
        check("navigation-keeps-history", doc()->history.fingerprint() == history);
        setScale(.5);
        GetScrollInfo(window, SB_HORZ, &nativeRange);
        check("native-range-disabled-when-page-fits", doc()->horizontal == 0 &&
              nativeRange.nMax - int(nativeRange.nPage) + 1 <= 0);
        sessions.clear();
        active = -1;
        clampScroll();
        return ok;
    }
    bool menuPanel() const {
        return panelKind == PanelKind::Functions || panelKind == PanelKind::Files ||
               panelKind == PanelKind::Settings;
    }
    double menuTop() const { return panelKind == PanelKind::Settings ? 138 : 16; }
    double menuBottom() const { return popupHeight() - (panelKind == PanelKind::Settings ? 60 : 16); }
    std::wstring commandLabel(int command, const wchar_t *label) const {
        const auto chord = shortcuts.forCommand(command);
        return std::wstring(label) + (chord.key ? L"\t" + chordLabel(chord) : L"");
    }
    void buildSettings() {
        menuRows.clear();
        menuScroll = 0;
        menuHover = menuFocus = -1;
        auto heading = [&](const wchar_t *label) { menuRows.push_back({0, label, L"", false, false, true}); };
        auto row = [&](int command, const wchar_t *label, const wchar_t *detail, bool checked = false) {
            menuRows.push_back({command, label, detail, true, checked});
        };
        if (settingsTab == 0) {
            heading(L"阅读与布局");
            row(7, L"左手模式", L"将工具栏放到左侧", leftHand);
            row(8, L"阅读调暗", L"降低阅读区域亮度，保留 PDF 原始颜色", dark);
            row(12, L"允许拖动工具栏", L"通过工具栏顶部的拖动区域调整位置", toolbarDraggable);
            row(13, L"重置工具栏位置", L"回到当前惯用手一侧的默认位置");
            heading(L"本地数据");
            row(80, L"打开个人数据目录", L"设置、最近文件、阅读位置、恢复记录与日志");
            heading(L"输入诊断");
            row(17, L"笔输入诊断", L"记录笔侧键及输入来源，供排查设备问题", diagnostics.active());
            row(18, L"打开诊断目录", L"查看输入日志与运行日志");
        } else if (settingsTab == 1) {
            heading(L"点击一项，然后按下新的快捷键");
            for (size_t i = 0; i < shortcutDefinitions.size(); ++i)
                row(100 + int(i), shortcutDefinitions[i].label, L" ");
            row(81, L"恢复默认快捷键", L"只重置此页的按键，不影响其他设置");
        } else {
            heading(L"InkHorn");
            row(0, L"当前版本", INKHORN_VERSION, false);
            menuRows.back().enabled = false;
            heading(L"使用说明");
            row(0, L"工具参数", L"再次点击已选工具，可调整颜色、线宽与形状");
            menuRows.back().enabled = false;
            row(0, L"文档导航", L"侧栏有章节、书签、缩略图和批注，Ctrl + 单击打开链接");
            menuRows.back().enabled = false;
            row(0, L"阅读与搜索", L"指针可跨页拖选，菜单可复制、高亮或添加下划线");
            menuRows.back().enabled = false;
            row(0, L"移动页面与缩放", L"空格 / 中键拖动 · Shift+滚轮横移 · Ctrl / Alt+滚轮缩放");
            menuRows.back().enabled = false;
            row(0, L"保存与分享", L"可打印或导出无批注副本。请主动保存原文件中的笔记");
            menuRows.back().enabled = false;
            row(0, L"便携数据", L"迁移个人状态时，将 InkHorn-data 与 EXE 一起复制");
            menuRows.back().enabled = false;
            heading(L"开源许可");
            row(10, L"第三方许可", L"查看程序内嵌的 PDFium 及其依赖的完整许可");
        }
        for (size_t i = 0; i < menuRows.size(); ++i)
            if (menuRows[i].enabled && !menuRows[i].heading) {
                menuFocus = int(i);
                break;
            }
    }
    void savePreferences() {
        // All windows share the same portable preferences. Prevent a stale window from
        // writing old shortcuts back on close, without reloading tools or document state.
        for (auto *other : windows) {
            if (other == this) continue;
            other->shortcuts = shortcuts;
            other->dark = dark;
            other->leftHand = leftHand;
            other->toolbarDraggable = toolbarDraggable;
            other->toolbarMoved = toolbarMoved;
            other->toolbarAnchorX = toolbarAnchorX;
            other->toolbarAnchorY = toolbarAnchorY;
            other->layout();
            if (other->panel && other->panelKind == PanelKind::Settings) {
                other->recordingShortcut = -1;
                other->settingsFeedback = L"设置已在其他窗口更新";
                other->buildSettings();
                InvalidateRect(other->panel, nullptr, FALSE);
            }
        }
        persistSettings();
        layout();
    }
    bool recordShortcut(KeyChord chord) {
        if (recordingShortcut < 0) return false;
        if (chord.key == VK_ESCAPE) {
            recordingShortcut = -1;
            settingsFeedback = L"已取消，原快捷键保持不变";
        } else if (chord.key != VK_CONTROL && chord.key != VK_SHIFT && chord.key != VK_MENU &&
                   chord.key != VK_LWIN && chord.key != VK_RWIN) {
            if (chord.key == VK_BACK) chord = {};
            const auto index = size_t(recordingShortcut);
            if (!Shortcuts::valid(chord))
                settingsFeedback = L"使用字母、数字、F 键或 Delete，可搭配 Ctrl / Shift；F3 已保留";
            else if (const int conflict = shortcuts.conflict(index, chord); conflict >= 0)
                settingsFeedback = L"此按键已用于「" + std::wstring(shortcutDefinitions[size_t(conflict)].label) + L"」，请换一个";
            else if (shortcuts.assign(index, chord)) {
                settingsFeedback = std::wstring(shortcutDefinitions[index].label) + L"：" + chordLabel(chord);
                recordingShortcut = -1;
                savePreferences();
            }
        }
        if (panel) InvalidateRect(panel, nullptr, FALSE);
        return true;
    }
    void settingsCommand(int command) {
        recordingShortcut = -1;
        if (command >= 100 && command < 100 + int(shortcutDefinitions.size())) {
            recordingShortcut = command - 100;
            settingsFeedback = L"请按新的快捷键；Esc 取消，Backspace 清除";
        } else if (command == 7 || command == 8 || command == 12 || command == 13) {
            if (command == 7) { leftHand = !leftHand; toolbarMoved = false; }
            if (command == 8) dark = !dark;
            if (command == 12) { toolbarDraggable = !toolbarDraggable; panelScroll = 0; }
            if (command == 13) toolbarMoved = false;
            savePreferences();
            for (auto &row : menuRows) {
                if (row.command == 7) row.checked = leftHand;
                if (row.command == 8) row.checked = dark;
                if (row.command == 12) row.checked = toolbarDraggable;
            }
            settingsFeedback = L"已保存，立即生效";
        } else if (command == 81) {
            shortcuts.reset();
            savePreferences();
            settingsFeedback = L"已恢复默认快捷键";
        } else if (command == 80) {
            const auto directory = portableDataDirectory();
            std::error_code error;
            std::filesystem::create_directories(directory, error);
            if (error || reinterpret_cast<INT_PTR>(ShellExecuteW(window, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                settingsFeedback = L"无法打开个人数据目录，请检查目录权限";
        } else if (command == 17) {
            toggleDiagnostics();
            for (auto &row : menuRows)
                if (row.command == 17) row.checked = diagnostics.active();
        } else if (command == 18) openDiagnosticDirectory();
        else if (command == 10) runCommand(10);
        if (panel) InvalidateRect(panel, nullptr, FALSE);
    }
    bool settingsTouchInput(UINT message, UINT id, double x, double y) {
        if (panelKind != PanelKind::Settings) return false;
        if (message == WM_POINTERDOWN && y >= menuTop() && y <= menuBottom()) {
            settingsTouch = id;
            settingsTouchY = y;
            settingsTouchScroll = menuScroll;
            settingsTouchRow = menuHit(x, y);
            settingsTouchMoved = false;
            return true;
        }
        if (!settingsTouch || settingsTouch != id) return false;
        if (std::abs(y - settingsTouchY) > 6) settingsTouchMoved = true;
        if (settingsTouchMoved)
            popupMenuScroll(settingsTouchScroll + settingsTouchY - y - menuScroll);
        if (message == WM_POINTERUP) {
            settingsTouch = 0;
            if (!settingsTouchMoved && settingsTouchRow >= 0 && settingsTouchRow == menuHit(x, y))
                panelInput(x, y);
        }
        return true;
    }
    bool savePanelSample(const wchar_t *path) {
        paintPanel();
        DIBSECTION bitmap{};
        if (!popupBitmap || !GetObjectW(popupBitmap, sizeof(bitmap), &bitmap) || !bitmap.dsBm.bmBits)
            return false;
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> pixels;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        const UINT width = UINT(bitmap.dsBm.bmWidth), height = UINT(std::abs(bitmap.dsBm.bmHeight));
        const UINT stride = UINT(bitmap.dsBm.bmWidthBytes);
        WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
        return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
               SUCCEEDED(wic->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppPBGRA, stride,
                                                    stride * height, static_cast<BYTE *>(bitmap.dsBm.bmBits), &pixels)) &&
               SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
               SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
               SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
               SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
               SUCCEEDED(frame->SetSize(width, height)) && SUCCEEDED(frame->SetPixelFormat(&pixelFormat)) &&
               SUCCEEDED(frame->WriteSource(pixels.Get(), nullptr)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    }
    bool settingsCheck() {
        std::ofstream report("settings-check-results.txt");
        report << std::unitbuf;
        const auto original = settingsText();
        const auto history = doc() ? doc()->history.fingerprint() : std::string{};
        functionsMenu();
        bool ok = std::none_of(menuRows.begin(), menuRows.end(), [](const auto &row) {
            return row.command == 7 || row.command == 8 || row.command == 10 ||
                   row.command == 12 || row.command == 13 || row.command == 17 || row.command == 18;
        });
        runCommand(9);
        ok = ok && panel && panelKind == PanelKind::Settings && menuHit(30, 100) == -1;
        ok = savePanelSample(L"settings-general.png") && ok;
        report << "open-and-render: " << ok << '\n';
        const auto handle = panel;
        settingsCommand(7);
        settingsCommand(8);
        settingsCommand(12);
        ok = ok && panel == handle && leftHand && dark && toolbarDraggable;
        // Settings and legacy base preferences roundtrip without touching personal storage.
        App restored;
        restored.parseSettings(settingsText());
        ok = ok && restored.leftHand && restored.dark && restored.toolbarDraggable;
        report << "toggle-and-roundtrip: " << ok << '\n';
        popupKey(VK_RIGHT);
        ok = ok && settingsTab == 1 && menuScroll == 0;
        ok = savePanelSample(L"settings-shortcuts.png") && ok;
        settingsCommand(100); // Open PDF: conflict, cancellation, then successful reassignment.
        recordShortcut({'S', 1});
        ok = ok && recordingShortcut == 0 && shortcuts.match({'O', 1}) == 1 && !settingsFeedback.empty();
        popupKey(VK_ESCAPE);
        ok = ok && panel && recordingShortcut == -1 && shortcuts.match({'O', 1}) == 1;
        settingsCommand(100);
        recordShortcut({'Q', 1});
        restored.parseSettings(settingsText());
        ok = ok && shortcuts.match({'Q', 1}) == 1 && !shortcuts.match({'O', 1}) && restored.shortcuts.match({'Q', 1}) == 1;
        settingsCommand(100);
        popupKey(VK_BACK);
        ok = ok && !shortcuts.forCommand(1).key && !shortcuts.match({'Q', 1});
        settingsCommand(81);
        ok = ok && shortcuts.match({'O', 1}) == 1;
        report << "shortcut-edit-and-reset: " << ok << '\n';
        popupMenuScroll(1e6);
        ok = ok && menuScroll > 0 && menuHit(40, menuTop() - 1) == -1 && menuHit(40, menuBottom() + 1) == -1;
        popupKey(VK_DOWN);
        ok = ok && menuScroll == 86 && menuFocus == 2;
        report << "scroll-and-navigation: " << ok << '\n';
        const double touchStart = menuTop() + 60;
        settingsTouchInput(WM_POINTERDOWN, 99, 40, touchStart);
        settingsTouchInput(WM_POINTERUPDATE, 99, 40, touchStart - 70);
        settingsTouchInput(WM_POINTERUP, 99, 40, touchStart - 70);
        ok = ok && menuScroll == 156 && recordingShortcut == -1 && !settingsTouch;
        popupKey(VK_RIGHT);
        ok = ok && settingsTab == 2 && menuScroll == 0;
        ok = savePanelSample(L"settings-about.png") && ok;
        popupKey(VK_ESCAPE);
        ok = ok && !panel;
        // A former tool key must stop working after reassignment; modified letters must not leak to tools.
        size_t penIndex = 0;
        while (shortcutDefinitions[penIndex].command != 31) ++penIndex;
        shortcuts.assign(penIndex, {'Q', 0});
        tool = 0;
        SendMessageW(window, WM_KEYDOWN, '2', 0);
        ok = ok && tool == 0;
        SendMessageW(window, WM_KEYDOWN, 'Q', 0);
        ok = ok && tool == 1;
        shortcuts.assign(penIndex, {VK_F10, 0});
        tool = 0;
        SendMessageW(window, WM_SYSKEYDOWN, VK_F10, 0);
        ok = ok && tool == 1;
        report << "command-routing: " << ok << '\n';
        const auto extension = original.find(" PBKEY1");
        App legacy;
        legacy.parseSettings(original.substr(0, extension));
        ok = ok && legacy.shortcuts.match({'O', 1}) == 1 &&
             std::equal(legacy.colors.begin(), legacy.colors.end(), colors.begin(), [](Color a, Color b) {
                 return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
             });
        parseSettings(original);
        const auto legacyUi = original.find(" PBUI2");
        legacy.parseSettings(original.substr(0, legacyUi));
        ok = ok && legacy.widths == widths;
        report << "legacy-settings: " << ok << '\n';
        RECT bounds{};
        GetWindowRect(window, &bounds);
        SetWindowPos(window, nullptr, 0, 0, LONG(680 * dpi()), LONG(420 * dpi()), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        runCommand(9);
        ok = ok && popupWidth() <= width() && popupHeight() <= height() && menuBottom() > menuTop();
        ok = savePanelSample(L"settings-compact.png") && ok;
        panelInput(popupWidth() - 50, 40);
        ok = ok && !panel;
        report << "compact-layout: " << ok << '\n';
        SetWindowPos(window, nullptr, 0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return ok && (!doc() || doc()->history.fingerprint() == history);
    }
    double menuRowHeight(const MenuRow &row) const {
        return row.heading ? 28 : (!row.detail.empty() ? 58 : 36);
    }
    double menuHeight() const {
        double height = 0;
        for (const auto &row : menuRows)
            height += menuRowHeight(row);
        return height;
    }
    int menuHit(double x, double y) const {
        if (x < 16 || x > popupWidth() - 16 || y < menuTop() || y > menuBottom())
            return -1;
        double top = menuTop() - menuScroll;
        for (size_t i = 0; i < menuRows.size(); ++i) {
            const auto &row = menuRows[i];
            if (y >= top && y < top + menuRowHeight(row))
                return !row.heading && row.enabled ? int(i) : -1;
            top += menuRowHeight(row);
        }
        return -1;
    }
    int mergeInsertionAt(double y) const {
        double top = 16 - menuScroll;
        for (const auto &row : menuRows) {
            const double rowHeight = menuRowHeight(row);
            if (row.command >= 1000 && y < top + rowHeight / 2)
                return std::clamp(row.command - 1000, 0, int(sessions.size()));
            top += rowHeight;
        }
        return int(sessions.size());
    }
    double mergeInsertionLineY() const {
        double top = 16 - menuScroll;
        for (const auto &row : menuRows) {
            if (!row.heading && (row.command < 1000 || row.command - 1000 >= mergeInsert))
                break;
            top += menuRowHeight(row);
        }
        return std::clamp(top, 18.0, popupHeight() - 18);
    }
    void buildMenu() {
        menuRows.clear();
        menuScroll = 0;
        menuHover = menuFocus = -1;
        auto heading = [&](const wchar_t *name) { menuRows.push_back({0, name, L"", false, false, true}); };
        auto item = [&](int command, const wchar_t *label, bool enabled = true, bool checked = false) {
            menuRows.push_back({command, label, L"", enabled, checked, false});
        };
        if (panelKind == PanelKind::Files) {
            heading(L"已打开文件");
            if (sessions.empty())
                item(0, L"尚未打开文档", false);
            for (size_t i = 0; i < sessions.size(); ++i) {
                const auto &s = sessions[i];
                menuRows.push_back({1000 + int(i),
                                    s.path.filename().wstring() + (s.history.dirty() ? L"  •" : L""),
                                    s.path.parent_path().wstring(), true, int(i) == active, false});
            }
        } else {
            const bool ready = doc() && !doc()->loading;
            heading(L"文件");
            item(1, commandLabel(1, L"打开 PDF…").c_str());
            item(14, commandLabel(14, L"保存").c_str(), ready && !doc()->outputBusy);
            item(3, commandLabel(3, L"另存为…").c_str(), ready && !doc()->outputBusy);
            item(47, L"导出无批注副本…", ready && !doc()->saving && !doc()->outputBusy);
            item(40, commandLabel(40, L"打印…").c_str(), ready && doc()->printAllowed && !doc()->saving && !doc()->outputBusy);
            item(2, commandLabel(2, L"关闭文件").c_str(), ready);
            heading(L"编辑");
            item(15, commandLabel(15, L"撤销").c_str(), ready && doc()->history.cursor > 0);
            item(16, commandLabel(16, L"重做").c_str(), ready && doc()->history.cursor + 1 < doc()->history.states.size());
            item(11, commandLabel(11, L"删除所选笔记").c_str(), ready && selected.has_value());
            item(20, commandLabel(20, L"复制所选文字").c_str(), ready && doc()->selectionPage >= 0);
            item(42, commandLabel(42, L"高亮所选文字").c_str(), ready && doc()->selectionPage >= 0);
            item(43, commandLabel(43, L"添加下划线").c_str(), ready && doc()->selectionPage >= 0);
            heading(L"阅读与显示");
            item(48, L"后退\tAlt+←", ready && !doc()->reader.back.empty());
            item(49, L"前进\tAlt+→", ready && !doc()->reader.forward.empty());
            item(19, commandLabel(19, L"在文档中查找").c_str(), ready);
            item(4, commandLabel(4, L"适合宽度").c_str(), ready, ready && doc()->fit && !doc()->whole);
            item(45, L"适合整页", ready, ready && doc()->whole);
            item(46, L"双页阅读", ready, ready && doc()->spread);
            item(41, commandLabel(41, L"顺时针旋转 90°").c_str(), ready);
            item(44, L"逆时针旋转 90°", ready);
            item(5, commandLabel(5, L"隐藏笔记").c_str(), ready, ready && doc()->hidden);
            item(6, commandLabel(6, L"全屏").c_str(), true, fullscreen);
            heading(L"偏好");
            item(9, commandLabel(9, L"设置…").c_str());
        }
        for (size_t i = 0; i < menuRows.size(); ++i)
            if (menuRows[i].enabled && !menuRows[i].heading) {
                menuFocus = int(i);
                break;
            }
    }
    void paintMenu(ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b) {
        const float w = float(popupWidth()), h = float(popupHeight());
        const bool settings = panelKind == PanelKind::Settings;
        auto set = [&](Color c) {
            b->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f));
        };
        auto text = [&](const std::wstring &label, D2D1_RECT_F box, Color c, bool compact = false) {
            set(c);
            rt->DrawTextW(label.c_str(), UINT32(label.size()), compact ? smallFormat.Get() : format.Get(),
                          box, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        };
        if (settings) {
            text(L"设置", D2D1::RectF(30, 27, w - 100, 53), Theme::text);
            set(Theme::inset);
            rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 76, 24, w - 24, 56), 10, 10), b);
            text(L"关闭", D2D1::RectF(w - 64, 31, w - 28, 54), Theme::text, true);
            const wchar_t *tabs[] = {L"常规", L"快捷键", L"关于与说明"};
            for (int tab = 0; tab < 3; ++tab) {
                const float x = 24.f + tab * 142;
                if (tab == settingsTab) {
                    set({230, 237, 250, 255});
                    rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, 92, x + 134, 128), 11, 11), b);
                }
                text(tabs[tab], D2D1::RectF(x + 16, 101, x + 130, 124),
                     tab == settingsTab ? Theme::accent : Theme::muted);
            }
            const std::wstring hint = !settingsFeedback.empty() ? settingsFeedback :
                (settingsTab == 1 ? L"Esc 取消录入 · Backspace 清除 · F3 / Esc 与文本编辑按键保留各自用途" :
                                   L"更改自动保存 · ← → 切换分类 · ↑ ↓ 选择 · Enter 操作 · Esc 关闭");
            text(hint, D2D1::RectF(30, h - 46, w - 30, h - 18), Theme::muted, true);
        }
        rt->PushAxisAlignedClip(D2D1::RectF(16, float(menuTop()), w - 16, float(menuBottom())), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float y = float(menuTop() - menuScroll);
        for (size_t i = 0; i < menuRows.size(); ++i) {
            const auto &row = menuRows[i];
            const float rowHeight = float(menuRowHeight(row));
            if (y + rowHeight >= menuTop() && y < menuBottom()) {
                if (!row.heading && (int(i) == menuHover || row.checked)) {
                    set(row.checked ? Color{230, 237, 250, 255} : Theme::inset);
                    rt->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(17, y + 2, w - 17, y + rowHeight - 2), 10, 10), b);
                }
                if (settings && int(i) == menuFocus && row.enabled) {
                    set(Theme::accent);
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(18, y + 3, w - 18, y + rowHeight - 3), 10, 10), b, 1);
                }
                const auto tone = row.heading || !row.enabled ? Theme::muted : Theme::text;
                if (row.heading)
                    text(row.label, D2D1::RectF(28, y + 7, w - 28, y + rowHeight), tone, true);
                else {
                    const size_t tab = row.label.find(L'\t');
                    const bool binding = settings && row.command >= 100 && row.command < 100 + int(shortcutDefinitions.size());
                    const bool toggle = settings && (row.command == 7 || row.command == 8 || row.command == 12 || row.command == 17);
                    text(row.label.substr(0, tab),
                         D2D1::RectF(30, y + (binding ? 20 : 9), w - (binding ? 220 : (toggle ? 92 : (tab == std::wstring::npos ? 30 : 140))), y + (binding ? 46 : 33)),
                         settings && !row.enabled ? Theme::text : tone);
                    if (tab != std::wstring::npos)
                        text(row.label.substr(tab + 1), D2D1::RectF(w - 138, y + 10, w - 26, y + 33),
                             Theme::muted, true);
                    if (!row.detail.empty() && !binding)
                        text(row.detail, D2D1::RectF(30, y + 32, w - (toggle ? 92 : 30), y + 54), Theme::muted, true);
                    if (binding) {
                        const auto index = size_t(row.command - 100);
                        const bool recording = recordingShortcut == int(index);
                        set(recording ? Color{230, 237, 250, 255} : Theme::inset);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 210, y + 10, w - 30, y + 48), 10, 10), b);
                        text(recording ? L"请按快捷键…" : chordLabel(shortcuts.at(index)),
                             D2D1::RectF(w - 196, y + 22, w - 36, y + 45), recording ? Theme::accent : Theme::text, true);
                    }
                    if (toggle) {
                        set(row.checked ? Theme::accent : Color{199, 207, 221, 255});
                        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(w - 78, y + 17, w - 34, y + 41), 12, 12), b);
                        set({255, 255, 255, 255});
                        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w - (row.checked ? 46 : 66), y + 29), 9, 9), b);
                    } else if (settings && row.enabled && !binding) {
                        text(L"›", D2D1::RectF(w - 44, y + 9, w - 28, y + 32), Theme::muted);
                    }
                    if (row.checked) {
                        set(Theme::accent);
                        rt->FillRoundedRectangle(
                            D2D1::RoundedRect(D2D1::RectF(21, y + 12, 24, y + rowHeight - 12), 1.5f, 1.5f),
                            b);
                    }
                }
            }
            y += rowHeight;
        }
        if (panelKind == PanelKind::Files && mergeSource && mergeInsert >= 0) {
            const float insertionY = float(mergeInsertionLineY());
            set({37, 117, 238, 255});
            rt->DrawLine(D2D1::Point2F(30, insertionY), D2D1::Point2F(w - 30, insertionY), b, 2);
        }
        rt->PopAxisAlignedClip();
        const double visible = menuBottom() - menuTop();
        const double overflow = menuHeight() - visible;
        if (overflow > 0) {
            const float track = float(visible - 8), thumb = std::max(24.f, float(track * visible / menuHeight()));
            const float top = float(menuTop() + 4) + float(menuScroll / overflow) * (track - thumb);
            set({195, 205, 222, 255});
            rt->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(w - 14, top, w - 11, top + thumb), 1.5f, 1.5f), b);
        }
    }
    void popupMenuScroll(double delta) {
        menuScroll = std::clamp(menuScroll + delta, 0.0, std::max(0.0, menuHeight() - (menuBottom() - menuTop())));
        menuHover = -1;
        if (mergeSource && panel) {
            POINT screen{};
            if (GetCursorPos(&screen)) {
                ScreenToClient(panel, &screen);
                mergeInsert = mergeInsertionAt(screen.y / dpi());
            }
        }
        if (panel)
            InvalidateRect(panel, nullptr, FALSE);
    }
    void runCommand(int command) {
        if (!(command == 10 && panel && panelKind == PanelKind::Settings))
            closePanel();
        if (command >= 1000) {
            activate(command - 1000);
            return;
        }
        switch (command) {
        case 1:
            open(dialog(false));
            break;
        case 2:
            closeDocument(active);
            break;
        case 3:
            save(true);
            break;
        case 4: case 41: case 44: case 45: case 46:
            viewCommand(command);
            break;
        case 40: case 47:
            outputDocument(command == 40);
            break;
        case 42: case 43:
            markupSelection(command == 42 ? Kind::Highlight : Kind::Underline);
            break;
        case 48: case 49:
            historyJump(command == 49);
            break;
        case 5:
            if (doc())
                doc()->hidden = !doc()->hidden;
            selected.reset();
            invalidate();
            break;
        case 6:
            toggleFullscreen();
            break;
        case 7:
            leftHand = !leftHand;
            toolbarMoved = false;
            layout();
            break;
        case 8:
            dark = !dark;
            invalidate();
            break;
        case 9:
            settingsTab = 0;
            settingsFeedback.clear();
            openPopup(PanelKind::Settings);
            break;
        case 10: {
            auto resource = FindResourceW(instance, MAKEINTRESOURCEW(200), RT_RCDATA);
            auto data = resource ? LoadResource(instance, resource) : nullptr;
            const char *bytes = data ? static_cast<const char *>(LockResource(data)) : nullptr;
            int length = resource ? int(SizeofResource(instance, resource)) : 0;
            if (bytes && length) {
                int count = MultiByteToWideChar(CP_UTF8, 0, bytes, length, nullptr, 0);
                std::wstring content(count, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, bytes, length, content.data(), count);
                auto view = CreateWindowExW(WS_EX_APPWINDOW, L"EDIT", L"第三方许可 — InkHorn",
                                            WS_OVERLAPPEDWINDOW | WS_VISIBLE | ES_MULTILINE | ES_READONLY |
                                                ES_AUTOVSCROLL | WS_VSCROLL | WS_HSCROLL,
                                            CW_USEDEFAULT, CW_USEDEFAULT, 760, 640, window, nullptr, instance,
                                            nullptr);
                SendMessageW(view, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
                SendMessageW(view, EM_SETLIMITTEXT, 0x7ffffffe, 0);
                SetWindowTextW(view, content.c_str());
            }
            break;
        }
        case 11:
            deleteSelected();
            break;
        case 12:
            toolbarDraggable = !toolbarDraggable;
            panelScroll = 0;
            persistSettings();
            layout();
            break;
        case 13:
            toolbarMoved = false;
            persistSettings();
            layout();
            break;
        case 14:
            save();
            break;
        case 15:
            undo(false);
            break;
        case 16:
            undo(true);
            break;
        case 17:
            toggleDiagnostics();
            break;
        case 18:
            openDiagnosticDirectory();
            break;
        case 19:
            openSearch();
            break;
        case 20:
            copyText();
            break;
        case 21:
            if (doc() && !doc()->loading) {
                SetFocus(pageEdit);
                SendMessageW(pageEdit, EM_SETSEL, 0, -1);
            }
            break;
        case 22:
        case 23:
            if (!sessions.empty())
                activate((active + int(sessions.size()) + (command == 23 ? -1 : 1)) % int(sessions.size()));
            break;
        case 24:
            undo(true);
            break;
        default:
            if (command >= 30 && command <= 35) {
                finishGesture();
                tool = command - 30;
                selected.reset();
                invalidate();
            }
            break;
        }
    }
    static KeyChord pressedChord(WPARAM key) {
        return {unsigned(key), (GetKeyState(VK_CONTROL) < 0 ? 1u : 0u) |
                                   (GetKeyState(VK_SHIFT) < 0 ? 2u : 0u)};
    }
    bool shortcutKey(WPARAM key, bool textInput = false) {
        if (GetKeyState(VK_MENU) < 0 || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)
            return false;
        const auto chord = pressedChord(key);
        const int command = shortcuts.match(chord);
        // Native edit controls retain copy/paste, selection, typing and search navigation.
        if (!command || (textInput && (!(chord.modifiers & 1) || (command != 9 && command != 19) ||
                                      key == 'A' || key == 'C' || key == 'V' || key == 'X' || key == 'Z' || key == 'Y')))
            return false;
        runCommand(command);
        return true;
    }
    void toggleFullscreen() {
        finishGesture();
        fullscreen = !fullscreen;
        if (fullscreen) {
            placement.length = sizeof(placement);
            GetWindowPlacement(window, &placement);
            SetWindowLongPtrW(window, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN | WS_HSCROLL);
            MONITORINFO m{};
            m.cbSize = sizeof(m);
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &m);
            SetWindowPos(window, nullptr, m.rcMonitor.left, m.rcMonitor.top,
                         m.rcMonitor.right - m.rcMonitor.left, m.rcMonitor.bottom - m.rcMonitor.top,
                         SWP_FRAMECHANGED | SWP_NOZORDER);
            showHeader = false;
        } else {
            SetWindowLongPtrW(window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN | WS_HSCROLL);
            SetWindowPlacement(window, &placement);
            SetWindowPos(window, nullptr, 0, 0, 0, 0,
                         SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
            showHeader = true;
        }
        layout();
    }
    void undo(bool redo) {
        if (auto *s = doc(); s && !s->loading && !s->saving) {
            finishGesture();
            if (redo)
                s->history.redo();
            else
                s->history.undo();
            recoverLater(*s);
            selected.reset();
            shapes.clear();
            invalidate();
        }
    }
    void setScale(double scale, std::optional<Point> anchor = {}) {
        RuntimeStage stage(RuntimeThread::Ui, "ui.zoom");
        stopInertia();
        if (auto *s = doc(); s && !s->loading) {
            scale = std::clamp(scale, .1, 4.0);
            if (std::abs(scale - s->scale) < .00001)
                return;
            finishGesture();
            double ratio = std::clamp(scale, .1, 4.0) / s->scale;
            const double available = width() - sidebarWidth() - 148;
            const double pageWidth = s->pages.empty() ? 595 : s->rowSize(s->page).w;
            const double gap = s->gap(s->page);
            const double focusX = anchor ? anchor->x - paperLeft() : available / 2;
            const double focusY = anchor ? anchor->y - header() : bodyHeight() / 2;
            const double centerX = s->horizontal + focusX - std::max(0.0, (available - gap - pageWidth * s->scale) / 2);
            const double gapOffset = (s->page / s->columns()) * 18.;
            s->scroll = (s->scroll + focusY - gapOffset) * ratio + gapOffset - focusY;
            s->scale = std::clamp(scale, .1, 4.0);
            s->horizontal = centerX * ratio + std::max(0.0, (available - gap - pageWidth * s->scale) / 2) - focusX;
            s->fit = s->whole = false;
            engine->cancelRender(s->id);
            s->pending = -1;
            s->pendingTicket = 0;
            clampScroll();
            updateFields();
            invalidate();
            requestPage();
        }
    }
    void submitEdit(HWND edit, bool commit) {
        stopInertia();
        if (!commit) {
            SetFocus(window);
            updateFields();
            return;
        }
        wchar_t buf[64]{};
        GetWindowTextW(edit, buf, 64);
        wchar_t *end = nullptr;
        double value = wcstod(buf, &end);
        bool valid = end != buf && std::isfinite(value);
        while (end && (*end == L' ' || *end == L'%'))
            ++end;
        valid = valid && end && !*end;
        auto *s = doc();
        if (!s || s->loading)
            return;
        if (edit == pageEdit) {
            valid = valid && std::floor(value) == value && value >= 1 && value <= s->pages.size();
            if (valid) {
                jump({int(value) - 1});
            }
        } else {
            valid = valid && value >= 10 && value <= 400;
            if (valid)
                setScale(value / 100);
        }
        if (!valid) {
            MessageBeep(MB_ICONWARNING);
            SendMessageW(edit, EM_SETSEL, 0, -1);
            notice = edit == pageEdit ? L"请输入有效页码（1 至总页数）。" : L"缩放请输入 10% 至 400%。";
            invalidate();
            return;
        }
        SetFocus(window);
        updateFields();
        invalidate();
    }
    void eraseAt(Point p) {
        auto *s = doc();
        if (!s)
            return;
        const auto before = erased.size();
        std::erase_if(erased, [&](const Stroke &st) {
            return st.page == gesturePage && hitSweep(st, startPoint, p, eraserWidth / s->scale / 2);
        });
        startPoint = p;
        if (before != erased.size())
            ++eraseRevision;
    }
    void down(double x, double y, bool barrel = false, double pressure = .5, bool pressureValid = false,
              double sampleTime = inputTime(), bool panRequested = false, bool preciseRequested = false,
              bool ctrlClick = false) {
        RuntimeStage stage(RuntimeThread::Ui, "ui.ink-down");
        stopInertia();
        if (closePrompt) {
            const int button = closeButtonHit(x, y);
            if (button >= 0)
                answerClosePrompt(button);
            return;
        }
        if (doc()) doc()->reader.linkTicket = 0;
        const bool wasPanelOpen = panel != nullptr;
        if (searchInput(x, y))
            return;
        const auto previousPanel = panelKind;
        if (panel) {
            closePanel();
        }
        if (fullscreen && !showHeader && y < 8) {
            showHeader = true;
            layout();
            return;
        }
        if (y < header()) {
            if (x > width() - 46) {
                closeWindow();
                return;
            }
            if (x > width() - 92) {
                ShowWindow(window, IsZoomed(window) ? SW_RESTORE : SW_MAXIMIZE);
                return;
            }
            if (x > width() - 138) {
                ShowWindow(window, SW_MINIMIZE);
                return;
            }
            if (x < fileEdge()) {
                if (x < 44) {
                    if (!wasPanelOpen || previousPanel != PanelKind::Functions)
                        functionsMenu();
                } else if (readerHit(x, y) == 0) {
                    sidebarClick(x, y);
                } else if (x >= fileLeft()) {
                    if (!wasPanelOpen || previousPanel != PanelKind::Files)
                        fileMenu();
                }
                return;
            }
            return;
        }
        if (x >= 0 && x < sidebarWidth()) {
            gesture = Gesture::Sidebar;
            lastScreen = {x, y};
            sidebarMoved = false;
            sidebarStart = doc()->reader.offset();
            return;
        }
        if (auto r = rail(); r.contains(x, y) && !panRequested && !spacePanHeld) {
            gesture = Gesture::Rail;
            railGrab = y >= r.position && y <= r.position + r.thumb ? y - r.position : r.thumb / 2;
            dragRail(y);
            return;
        }
        if (toolbarHandle(x, y)) {
            closePanel();
            const auto r = toolbar();
            toolbarGrabX = x - r.left;
            toolbarGrabY = y - r.top;
            gesture = Gesture::Toolbar;
            invalidate();
            return;
        }
        int button = toolHit(x, y);
        if (button >= 0) {
            if (button >= 6) {
                if (button == 6)
                    undo(false);
                if (button == 7)
                    undo(true);
                if (button == 8)
                    save();
                if (button == 9)
                    openSearch();
                return;
            }
            if (tool == button && button > 0) {
                if (!wasPanelOpen && configurableTool(button))
                    openPanel();
            } else {
                tool = button;
                selected.reset();
                invalidate();
            }
            return;
        }
        if (button == -2)
            return;
        auto *s = doc();
        if (!s) {
            const int hit = homeHit(x, y);
            if (hit == 30)
                open(dialog(false));
            else if (hit >= 40 && size_t(hit - 40) < homeRecentCount())
                openRecent(size_t(hit - 40));
            return;
        }
        if (s->loading)
            return;
        if (s->closing)
            return;
        if (panRequested || spacePanHeld) {
            beginPan(x, y, preciseRequested);
            invalidate();
            return;
        }
        int page = pageAt(x, y);
        lastScreen = {x, y, 0};
        startScroll = s->scroll;
        startHorizontal = s->horizontal;
        if (page < 0) {
            beginPan(x, y, false, true);
            return;
        }
        gesturePage = page;
        startPoint = pagePoint(x, y, page);
        if (ctrlClick && !wasPanelOpen) {
            gesture = Gesture::Link;
            return;
        }
        int effective = barrel ? 3 : tool;
        if (effective != 0)
            s->selectionPage = -1;
        if (s->hidden && effective != 0)
            return;
        if (effective == 3) {
            ++eraseRevision;
            gesture = Gesture::Erase;
            erased = s->history.current();
            eraseAt(startPoint);
            invalidate();
            return;
        }
        if (effective == 0) {
            s->selectionPage = -1;
            selected.reset();
            for (auto i = s->history.current().rbegin(); !s->hidden && i != s->history.current().rend(); ++i)
                if (i->page == page && hit(*i, startPoint.x, startPoint.y, 5 / s->scale)) {
                    selected = i->id;
                    workingStroke = *i;
                    gesture = Gesture::Move;
                    break;
                }
            if (!selected && s->textCache.contains(page)) {
                int character = s->textCache.at(page)->hit(startPoint, 2 / s->scale);
                if (character >= 0) {
                    s->selectionPage = s->selectionEnd = page;
                    selectionMouse = {x, y};
                    s->selectionTip = startPoint;
                    s->selectionFirst = s->selectionLast = character;
                    gesture = Gesture::Text;
                }
            }
            if (!selected && gesture != Gesture::Text)
                beginPan(x, y);
            invalidate();
            return;
        }
        gesture = Gesture::Draw;
        Kind kind = effective == 4 ? Kind::Marker : (effective == 5 ? shapeKind : Kind::Ink);
        double w = widths[effective];
        workingStroke = {++nextStroke, page, kind, colors[effective], w, {}};
        startPoint.width = kind == Kind::Ink ? pressureWidth(pressure, w, pressureValid) : w;
        workingStroke.points.push_back(startPoint);
        if (kind != Kind::Ink && kind != Kind::Marker)
            workingStroke.points.push_back(startPoint);
        stabilizer.reset(startPoint, sampleTime);
        invalidate();
    }
    void move(double x, double y, double pressure = .5, bool pressureValid = false,
              double sampleTime = inputTime()) {
        if (gesture == Gesture::Rail) {
            dragRail(y);
            return;
        }
        if (gesture == Gesture::Sidebar) {
            if (std::hypot(x - lastScreen.x, y - lastScreen.y) > 4) sidebarMoved = true;
            if (sidebarMoved && lastScreen.y >= listTop()) {
                doc()->reader.offset() = sidebarStart + lastScreen.y - y;
                visibleRows();
                invalidate();
            }
            return;
        }
        if (gesture == Gesture::Link) {
            if (std::hypot(x - lastScreen.x, y - lastScreen.y) <= 4) return;
            // Re-enter ordinary text, ink or pan handling from the actual down point.
            gesture = Gesture::None;
            down(lastScreen.x, lastScreen.y);
        }
        if (gesture == Gesture::Toolbar) {
            const auto r = toolbar();
            toolbarMoved = true;
            toolbarAnchorX = std::clamp(
                (x - toolbarGrabX - sidebarWidth() - 12) /
                    std::max(1.0, width() - sidebarWidth() - (r.right - r.left) - 36), 0.0, 1.0);
            toolbarAnchorY = std::clamp((y - toolbarGrabY - header() - 12) /
                                            std::max(1.0, bodyHeight() - (r.bottom - r.top) - 24),
                                        0.0, 1.0);
            updateTooltips();
            invalidate();
            return;
        }
        auto *s = doc();
        if (!s)
            return;
        if (gesture == Gesture::Pan) {
            if (preciseContactPan) {
                const auto movement = contactPanAxis.step(x - precisePanPoint.x, y - precisePanPoint.y, sampleTime);
                precisePanPoint = {x, y, 0};
                s->scroll -= movement.y;
                s->horizontal -= movement.x;
            } else {
                s->scroll = startScroll - (y - lastScreen.y);
                if (!verticalContactPan) s->horizontal = startHorizontal - (x - lastScreen.x);
            }
            clampScroll();
            if (!preciseContactPan) {
                momentum.sample(s->scroll, sampleTime);
                if (!verticalContactPan) horizontalMomentum.sample(s->horizontal, sampleTime);
            }
            requestPage();
            invalidate();
            return;
        }
        if (gesturePage < 0 || gesture == Gesture::None)
            return;
        auto p = pagePoint(x, y, gesturePage);
        if (gesture == Gesture::Text) {
            selectionMouse = {x, y};
            int end = pageAt(std::clamp(x, paperLeft(), paperRight()), y);
            if (end < 0) {
                end = std::min(firstPageAt(y - header() + s->scroll - 9), int(s->pages.size()) - 1);
                if (s->spread && end + 1 < int(s->pages.size()) && x > pageLeft(end + 1) - 7) ++end;
            }
            if (std::abs(end - gesturePage) >= 32) {
                if (toast.empty()) showToast(L"一次最多选择 32 页", true);
                return;
            }
            s->selectionEnd = end;
            s->selectionTip = pagePoint(x, y, end);
            auto found = s->textCache.find(end);
            s->selectionLast = found != s->textCache.end() ? found->second->nearest(s->selectionTip) : -1;
            requestText();
            invalidate();
            return;
        }
        if (gesture == Gesture::Erase) {
            eraseAt(p);
            invalidate();
            return;
        }
        if (gesture == Gesture::Move) {
            double dx = p.x - startPoint.x, dy = p.y - startPoint.y;
            translate(workingStroke, dx, dy);
            startPoint = p;
            shapes.erase(workingStroke.id);
            invalidate();
            return;
        }
        p.x = std::clamp(p.x, 0.0, s->pages[gesturePage].w);
        p.y = std::clamp(p.y, 0.0, s->pages[gesturePage].h);
        p.width = workingStroke.kind == Kind::Ink
                      ? pressureWidth(pressure, workingStroke.width, pressureValid)
                      : workingStroke.width;
        if (workingStroke.kind == Kind::Ink || workingStroke.kind == Kind::Marker) {
            p = stabilizer.filter(p, sampleTime, s->scale);
            auto q = workingStroke.points.back();
            if (std::hypot(p.x - q.x, p.y - q.y) * s->scale >= .12 ||
                std::abs(p.width - q.width) * s->scale >= .04)
                workingStroke.points.push_back(p);
        } else
            workingStroke.points.back() = p;
        invalidate();
    }
    void finishGesture(bool release = false) {
        RuntimeStage stage(RuntimeThread::Ui, "ui.ink-commit");
        auto *s = doc();
        const auto completed = gesture;
        if (completed == Gesture::Pan) {
            const double now = inputTime();
            const bool verticalCoast = release && !preciseContactPan && momentum.release(now);
            const bool horizontalCoast = release && !preciseContactPan && !verticalContactPan && horizontalMomentum.release(now);
            if (verticalCoast || horizontalCoast)
                SetTimer(window, 2, 16, nullptr);
            else
                stopInertia();
        }
        if (completed == Gesture::Toolbar) {
            persistSettings();
            updateTooltips();
        }
        if (s) {
            if (gesture == Gesture::Draw) {
                auto next = s->history.current();
                if (!workingStroke.points.empty()) {
                    next.push_back(workingStroke);
                    s->history.commit(std::move(next));
                }
            } else if (gesture == Gesture::Move) {
                auto next = s->history.current();
                for (auto &st : next)
                    if (selected && st.id == *selected)
                        st = workingStroke;
                s->history.commit(std::move(next));
            } else if (gesture == Gesture::Erase && erased.size() != s->history.current().size())
                s->history.commit(std::move(erased));
        }
        gesture = Gesture::None;
        gesturePage = -1;
        preciseContactPan = false;
        verticalContactPan = false;
        contactPanAxis.reset();
        if (completed == Gesture::Rail) railUntil = inputTime() + .95;
        if (s && (completed == Gesture::Rail || completed == Gesture::Pan) && !scrolling())
            rememberView();
        if (s && (completed == Gesture::Draw || completed == Gesture::Move || completed == Gesture::Erase))
            recoverLater(*s);
        liveValid = false;
        invalidate();
    }
    void releaseAt(double x, double y, bool ctrlClick = false) {
        if (gesture == Gesture::Sidebar) {
            move(x, y);
            finishGesture();
            if (!sidebarMoved && x >= 0 && x < sidebarWidth())
                sidebarClick(lastScreen.x, lastScreen.y);
            requestThumbnail();
            return;
        }
        if (gesture == Gesture::Link) {
            if (ctrlClick && std::hypot(x - lastScreen.x, y - lastScreen.y) <= 4 &&
                pageAt(x, y) == gesturePage) {
                auto &session = *doc();
                session.reader.linkTicket = nextRenderTicket++;
                cancelPreview(session);
                if (!smoke)
                    engine->link(session.id, gesturePage, startPoint, session.reader.linkTicket);
            }
            finishGesture();
            return;
        }
        // End at the real tip location without feeding pen-up's zero pressure into the filter.
        auto *s = doc();
        if (s && gesture == Gesture::Draw && gesturePage >= 0 &&
            (workingStroke.kind == Kind::Ink || workingStroke.kind == Kind::Marker)) {
            auto p = pagePoint(x, y, gesturePage, workingStroke.points.back().width);
            p.x = std::clamp(p.x, 0.0, s->pages[gesturePage].w);
            p.y = std::clamp(p.y, 0.0, s->pages[gesturePage].h);
            const auto last = workingStroke.points.back();
            if (std::hypot(p.x - last.x, p.y - last.y) > .01)
                workingStroke.points.push_back(p);
        } else if (gesture != Gesture::None)
            move(x, y);
        finishGesture(true);
    }
    void penInput(UINT message, const POINTER_PEN_INFO &info,
                  std::span<const POINTER_PEN_INFO> history = {}) {
        lastPenInput = inputTime();
        if (message == WM_POINTERENTER || message == WM_POINTERDOWN || message == WM_POINTERUP)
            endDriverPan();
        if (mouseContact && (middlePan || message != WM_POINTERDOWN))
            return;
        if (message != WM_POINTERLEAVE && !(info.pointerInfo.pointerFlags & POINTER_FLAG_CANCELED))
            usePenInput();
        const auto &pointer = info.pointerInfo;
        const UINT id = pointer.pointerId;
        const bool contact = (pointer.pointerFlags & POINTER_FLAG_INCONTACT) != 0;
        const bool owned = penContact.owns(id);
        penScreen = pointer.ptPixelLocation;
        penPositionKnown = true;
        const bool panRequested = spacePanHeld || (pointer.pointerFlags & POINTER_FLAG_THIRDBUTTON) != 0;
        penTemporaryEraser = !panRequested && penEraser(info.penFlags);
        penNear = (pointer.pointerFlags & POINTER_FLAG_INRANGE) != 0;
        penCoordinates.refresh(pointer.sourceDevice, message == WM_POINTERDOWN || message == WM_POINTERENTER);
        POINT origin{};
        ScreenToClient(window, &origin);
        const auto position = penCoordinates.screen(pointer);
        const double x = (position.x + origin.x) / dpi(), y = (position.y + origin.y) / dpi();
        const bool pressureValid = (info.penMask & PEN_MASK_PRESSURE) != 0;
        if (message == WM_POINTERLEAVE) {
            if (penContact.owns(id) && !contact) {
                finishGesture(); // Lost UP: end at the last contact point, never at a hover position.
                penContact.end();
                activePointer = 0;
            }
            if (penContact.active())
                penNear = true;
            if (!penNear)
                penTemporaryEraser = false;
            refreshCursor();
            return;
        }
        if (message == WM_POINTERENTER) {
            penNear = true;
            updateCursorAt(x, y);
            return;
        }
        if (pointer.pointerFlags & POINTER_FLAG_CANCELED) {
            cancelGesture();
            updateCursorAt(x, y);
            return;
        }
        if (message == WM_POINTERDOWN) {
            if (gesture != Gesture::None)
                finishGesture();
            penContact.end();
            activePointer = 0;
            mouseContact = false;
            if (!contact)
                return;
            if (!smoke) SetFocus(window);
            down(x, y, penTemporaryEraser, info.pressure / 1024.0, pressureValid, pointerSampleTime(pointer), panRequested, panRequested);
            // Closing a popup can dispatch capture changes synchronously. Arm only AFTER it closes.
            if (gesture != Gesture::None) {
                activePointer = id;
                penContact.begin(info);
            }
        } else if (message == WM_POINTERUP) {
            if (penContact.owns(id))
                releaseAt(x, y);
            if (penContact.owns(id))
                penContact.end();
            if (activePointer == id)
                activePointer = 0;
        } else if (message == WM_POINTERUPDATE) {
            if (!penContact.owns(id)) {
                if (!penContact.active())
                    hover(x, y);
            } else if (!contact) {
                finishGesture();
                penContact.end();
                activePointer = 0;
            } else {
                if (panRequested && gesture != Gesture::Pan && gesture != Gesture::Toolbar) {
                    finishGesture();
                    beginPan(x, y, true);
                }
                const bool shouldErase = tool == 3 || penTemporaryEraser;
                if ((gesture == Gesture::Draw || gesture == Gesture::Erase) &&
                    shouldErase != (gesture == Gesture::Erase)) {
                    // A driver can change pen end/device while already touching the page.
                    finishGesture();
                    down(x, y, penTemporaryEraser, info.pressure / 1024.0, pressureValid, pointerSampleTime(pointer));
                    if (gesture != Gesture::None)
                        penContact.begin(info);
                    else {
                        penContact.end();
                        activePointer = 0;
                    }
                } else if (gesture == Gesture::Pan || gesture == Gesture::Toolbar) {
                    if (penContact.accept(info))
                        move(x, y);
                } else {
                    auto sample = [&](const POINTER_PEN_INFO &sampleInfo) {
                        if (penEraser(sampleInfo.penFlags) != penTemporaryEraser ||
                            !penContact.accept(sampleInfo))
                            return;
                        const auto point = penCoordinates.screen(sampleInfo.pointerInfo);
                        move((point.x + origin.x) / dpi(), (point.y + origin.y) / dpi(), sampleInfo.pressure / 1024.0,
                             (sampleInfo.penMask & PEN_MASK_PRESSURE) != 0,
                             pointerSampleTime(sampleInfo.pointerInfo));
                    };
                    for (auto it = history.rbegin(); it != history.rend(); ++it)
                        sample(*it);
                    sample(info); // History may be absent or incomplete; repeated timestamps are ignored.
                }
            }
        }
        updateCursorAt(x, y);
        if (owned || (message == WM_POINTERDOWN && penContact.active()))
            presentInkIfDue();
    }
    bool inkQualityCheck() {
        ComPtr<IWICImagingFactory> wic;
        ComPtr<IWICBitmap> pixels;
        ComPtr<ID2D1RenderTarget> output;
        ComPtr<ID2D1BitmapRenderTarget> layer;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&wic))) ||
            FAILED(wic->CreateBitmap(512, 512, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &pixels)))
            return false;
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                 D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                  D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (FAILED(factory->CreateWicBitmapRenderTarget(pixels.Get(), props, &output)))
            return false;
        const auto size = D2D1::SizeF(512, 512);
        const auto resolution = D2D1::SizeU(1024, 1024);
        if (FAILED(output->CreateCompatibleRenderTarget(&size, &resolution, nullptr,
                                                        D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &layer)))
            return false;
        std::vector<Stroke> strokes{
            {++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 2,
             {{10, 100.2, 2}, {500, 100.2, 2}}},
            {++nextStroke, 0, Kind::Marker, {211, 47, 47, 72}, 12,
             {{10, 200, 12}, {500, 200, 12}, {10, 200, 12}}},
            {++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 2,
             {{350.2, 10, 2}, {350.2, 500, 2}}},
            {++nextStroke, 0, Kind::Marker, {211, 47, 47, 72}, 12,
             {{450, 10, 12}, {450, 500, 12}, {450, 10, 12}}}};
        // Thin oblique ink exposes pixel stair-steps; a steep pressure ramp
        // exposes non-tangent shoulders. Keep these inside an empty test area.
        strokes.push_back({++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, .65,
                           {{20.25, 280.35, .65}, {300.25, 350.35, .65}}});
        strokes.push_back({++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 4,
                           {{40, 390, 2}, {52, 390, 16}, {76, 390, 3}, {110, 390, 3}}});
        strokes.push_back({++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 20,
                           {{170.25, 410.35, 20}}});
        InkTiles tiles;
        size_t edgePixels = 0, diagonalCoverage = 0;
        bool ok = true;
        size_t previousUpdates = 0;
        std::vector<BYTE> data(512 * 512 * 4);
        auto saveSample = [&](const wchar_t *path) {
            ComPtr<IWICStream> stream;
            ComPtr<IWICBitmapEncoder> encoder;
            ComPtr<IWICBitmapFrameEncode> frame;
            if (SUCCEEDED(wic->CreateStream(&stream)) &&
                SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
                SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
                SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
                SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))) {
                frame->SetSize(512, 512);
                WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
                frame->SetPixelFormat(&pixelFormat);
                frame->WritePixels(512, 512 * 4, UINT(data.size()), data.data());
                frame->Commit();
                encoder->Commit();
            }
        };
        std::ofstream samples("ink-quality-samples.txt");
        for (int pass = 0; pass < 4; ++pass) {
            if (pass == 2) {
                layer.Reset();
                const auto denseResolution = D2D1::SizeU(1536, 1536);
                if (FAILED(output->CreateCompatibleRenderTarget(&size, &denseResolution, nullptr,
                                                                D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &layer)))
                    return false;
            }
            const bool shifted = (pass % 2) != 0;
            tiles.beginFrame();
            layer->BeginDraw();
            layer->Clear(D2D1::ColorF(0, 0, 0, 0));
            tiles.paint(layer.Get(), 1, 0, 1, 0, 0, strokes, shifted ? .23 : 0, shifted ? -.37 : 0,
                        1, {512, 512}, D2D1::RectF(0, 0, 512, 512),
                        [&](ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b, const Stroke &stroke,
                            double x, double y, double scale, const Bounds *clip) {
                            vectorStroke(rt, b, stroke, x, y, scale, clip);
                        });
            ComPtr<ID2D1Bitmap> image;
            if (FAILED(layer->EndDraw()) || FAILED(layer->GetBitmap(&image)))
                return false;
            output->BeginDraw();
            output->Clear(D2D1::ColorF(0, 0, 0, 0));
            output->DrawBitmap(image.Get(), D2D1::RectF(0, 0, 512, 512), 1,
                                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (FAILED(output->EndDraw()) || FAILED(pixels->CopyPixels(nullptr, 512 * 4, UINT(data.size()), data.data())))
                return false;
            auto alpha = [&](int x, int y) { return data[(y * 512 + x) * 4 + 3]; };
            for (int x : {100, 169, 170, 171, 254, 255, 256, 257, 340, 341, 342, 400}) {
                samples << "pass=" << pass << " x=" << x << " ink=" << int(alpha(x, 100))
                        << " marker=" << int(alpha(x, 200)) << '\n';
                ok = ok && alpha(x, 100) > 128 &&
                     std::abs(int(alpha(x, 100)) - int(alpha(100, 100))) <= 1 &&
                     alpha(x, 200) >= 71 && alpha(x, 200) <= 73;
                for (int y = 97; y <= 103; ++y)
                    if (alpha(x, y) > 0 && alpha(x, y) < 250)
                        ++edgePixels;
            }
            for (int y : {150, 169, 170, 171, 254, 255, 256, 257, 340, 341, 342, 400})
                ok = ok && alpha(350, y) > 128 &&
                     std::abs(int(alpha(350, y)) - int(alpha(350, 150))) <= 1 &&
                     alpha(450, y) >= 71 && alpha(450, y) <= 73;
            int minCoverage = 10000, maxCoverage = 0;
            const bool axesOk = ok;
            for (int x = 30; x < 290; ++x) {
                const double lineY = 280.35 + (x + .5 - (shifted ? .23 : 0) - 20.25) * .25 +
                                     (shifted ? -.37 : 0);
                int coverage = 0;
                for (int y = int(lineY) - 2; y <= int(lineY) + 2; ++y)
                    coverage += alpha(x, y);
                minCoverage = std::min(minCoverage, coverage);
                maxCoverage = std::max(maxCoverage, coverage);
                // At 2x, bilinear resolve averages all four samples. The 3x
                // fractional-DPI stress pass has a wider coverage range.
                ok = ok && coverage > (pass < 2 ? 120 : 35) && coverage <= (pass < 2 ? 220 : 260);
                if (coverage > (pass < 2 ? 120 : 35))
                    ++diagonalCoverage;
            }
            samples << "pass=" << pass << " axes_ok=" << axesOk << " diagonal_min=" << minCoverage
                    << " diagonal_max=" << maxCoverage << '\n';
            if (shifted)
                ok = ok && tiles.updates == previousUpdates;
            previousUpdates = tiles.updates;
            if (pass == 1)
                saveSample(L"ink-quality-2x.png");
        }
        ok = ok && edgePixels > 0;
        std::ofstream report("ink-quality-results.json");
        report << "{\n  \"passed\": " << (ok ? "true" : "false")
               << ",\n  \"antialiased_edge_samples\": " << edgePixels
               << ",\n  \"thin_diagonal_covered_columns\": " << diagonalCoverage
               << ",\n  \"tile_updates\": " << tiles.updates << "\n}\n";
        saveSample(L"ink-quality.png");
        return ok;
    }
    bool profileScroll(const std::filesystem::path &path, double scale = 1) {
        open(path);
        if (!doc())
            return false;
        doc()->fit = false;
        doc()->scale = std::clamp(scale, .1, 4.0);
        auto pumpUntil = [&](auto ready) {
            const auto deadline = GetTickCount64() + 30000;
            while (!ready() && GetTickCount64() < deadline) {
                MsgWaitForMultipleObjectsEx(0, nullptr, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                MSG message{};
                while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
            return ready();
        };
        if (!pumpUntil([&] { return doc() && !doc()->loading; }))
            return false;
        std::vector<size_t> pagePoints(doc()->pages.size());
        for (const auto &stroke : doc()->history.current())
            if (stroke.page >= 0 && size_t(stroke.page) < pagePoints.size())
                pagePoints[stroke.page] += stroke.points.size();
        doc()->page = int(std::max_element(pagePoints.begin(), pagePoints.end()) - pagePoints.begin());
        const double origin = topOf(doc()->page);
        doc()->scroll = origin;
        layout();
        for (int page = doc()->page; page < std::min(doc()->page + 2, int(doc()->pages.size())); ++page) {
            engine->render(doc()->id, page, std::clamp(doc()->scale * dpi(), .1, 4.0), false);
            if (!pumpUntil([&] { return doc()->cache.contains(page); }))
                return false;
        }
        size_t points = 0, maxPoints = 0;
        double widest = 0;
        for (const auto &stroke : doc()->history.current()) {
            points += stroke.points.size();
            maxPoints = std::max(maxPoints, stroke.points.size());
            const auto b = bounds(stroke);
            widest = std::max(widest, b.r - b.l);
        }
        invalidate();
        paint();
        const double initialMs = lastPaintMilliseconds;
        const auto before = inkTiles.updates;
        std::vector<double> frames;
        for (int i = 0; i < 12; ++i) {
            doc()->scroll = origin + 180 * (1 - std::cos((i + 1) * .23));
            clampScroll();
            invalidate();
            paint();
            frames.push_back(lastPaintMilliseconds);
        }
        std::sort(frames.begin(), frames.end());
        std::ofstream report("document-scroll-profile.json");
        report << "{\n  \"strokes\": " << doc()->history.current().size()
               << ",\n  \"tested_page\": " << doc()->page
               << ",\n  \"points\": " << points << ",\n  \"max_points_per_stroke\": " << maxPoints
               << ",\n  \"widest_stroke\": " << widest << ",\n  \"scale\": " << doc()->scale
               << ",\n  \"dpi\": " << dpi() << ",\n  \"initial_ms\": " << initialMs
               << ",\n  \"scroll_p95_ms\": " << frames[10] << ",\n  \"scroll_max_ms\": " << frames.back()
               << ",\n  \"scroll_raster_builds\": " << inkTiles.updates - before
               << ",\n  \"raster_bytes\": " << inkTiles.bytes << "\n}\n";
        return true;
    }
    bool shortStrokeCheck() {
        Session demo;
        demo.id = 997;
        demo.path = L"short-stroke-benchmark.pdf";
        demo.loading = demo.fit = false;
        demo.pages.resize(120);
        std::vector<Stroke> seeded;
        for (int i = 0; i < 1600; ++i) {
            Stroke s{++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 1.5, {}};
            for (int j = 0; j < 12; ++j)
                s.points.push_back({40 + (i % 40) * 12.0 + j * .6,
                                    40 + (i / 40) * 15.0 + std::sin(j * .4) * 2, 1.5});
            seeded.push_back(std::move(s));
        }
        demo.history.reset(std::move(seeded));
        sessions.push_back(std::move(demo));
        active = 0;
        layout();
        invalidate();
        paint();
        const auto root = std::filesystem::current_path() /
                          ("short-stroke-test-" + std::to_string(GetCurrentProcessId()));
        storage = std::make_unique<Storage>(root / "recovery");
        for (int i = 0; i < 256; ++i)
            PostMessageW(window, WM_NULL, 0, 0);
        nextInkPresent = 0;
        const auto beforeRefresh = paints;
        invalidate();
        presentInkIfDue();
        MSG queued{};
        const bool refreshWithInputPending = paints > beforeRefresh &&
            PeekMessageW(&queued, window, WM_NULL, WM_NULL, PM_NOREMOVE);
        const auto afterRefresh = paints;
        invalidate();
        presentInkIfDue(nextInkPresent - .001);
        const bool boundedRefresh = paints == afterRefresh;
        while (PeekMessageW(&queued, window, WM_NULL, WM_NULL, PM_REMOVE)) {}
        std::vector<double> contacts, commits;
        double worst = 0;
        int worstStroke = -1;
        tool = 1;
        for (int i = 0; i < 400; ++i) {
            const double x = pageLeft(0) + (60 + (i % 30) * 15.0) * doc()->scale;
            const double y = header() + topOf(0) + (60 + (i / 30) * 20.0) * doc()->scale;
            const auto start = inputTime();
            down(x, y, false, .02, true);
            for (int j = 1; j <= 8; ++j)
                move(x + j * 1.2, y + std::sin(j * .4) * 3, .02 + j * .01, true);
            paint();
            contacts.push_back((inputTime() - start) * 1000);
            const auto up = inputTime();
            smoke = false; // Exercise the production recovery queue as well as rendering.
            finishGesture();
            smoke = true;
            paint();
            const double elapsed = (inputTime() - up) * 1000;
            commits.push_back(elapsed);
            if (elapsed > worst) {
                worst = elapsed;
                worstStroke = i;
            }
        }
        auto percentile = [](std::vector<double> values) {
            std::sort(values.begin(), values.end());
            return values[size_t((values.size() - 1) * .95)];
        };
        const bool complete = doc()->history.current().size() == 2000;
        storage->flush();
        const auto writes = storage->recoveryWrites();
        const auto errors = storage->lastError();
        storage.reset();
        for (const auto &file : std::filesystem::directory_iterator(root / "recovery"))
            std::filesystem::remove(file.path());
        std::filesystem::remove(root / "recovery");
        std::filesystem::remove(root);
        const double contactP95 = percentile(contacts), commitP95 = percentile(commits);
        const bool ok = complete && errors.empty() && refreshWithInputPending && boundedRefresh &&
                        contactP95 < 33 && commitP95 < 33 && worst < 100;
        std::ofstream report("short-stroke-results.json");
        report << "{\n  \"passed\": " << (ok ? "true" : "false")
               << ",\n  \"seeded_strokes\": 1600,\n  \"new_strokes\": 400,\n  \"contact_p95_ms\": " << contactP95
               << ",\n  \"commit_p95_ms\": " << commitP95 << ",\n  \"commit_max_ms\": " << worst
               << ",\n  \"worst_stroke\": " << worstStroke
               << ",\n  \"refresh_with_input_pending\": " << (refreshWithInputPending ? "true" : "false")
               << ",\n  \"bounded_refresh\": " << (boundedRefresh ? "true" : "false")
               << ",\n  \"recovery_writes\": " << writes << "\n}\n";
        sessions.clear();
        active = -1;
        return ok;
    }
    bool performanceCheck() {
        Session demo;
        demo.id = 999;
        demo.path = L"性能测试.pdf";
        demo.loading = false;
        demo.fit = false;
        demo.pages.resize(120);
        std::vector<Stroke> initial;
        for (int i = 0; i < 80; ++i) {
            Stroke s{++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 1.5, {}};
            for (int j = 0; j < 160; ++j)
                s.points.push_back({45 + (i % 10) * 48 + std::sin(j * .15) * 14, 45 + (i / 10) * 76 + j * .22,
                                    1.2 + .6 * std::sin(j * .08)});
            initial.push_back(std::move(s));
        }
        demo.history.reset(std::move(initial));
        sessions.push_back(std::move(demo));
        active = 0;
        layout();
        invalidate();
        paint();
        const double initialMs = lastPaintMilliseconds;
        std::vector<double> idle, writing;
        size_t rebuiltDuringWriting = 0, maxLiveGeometry = 0, idleGeometry = 0, maxBoundsPoints = 0;
        for (int i = 0; i < 8; ++i) {
            invalidate();
            paint();
            idle.push_back(lastPaintMilliseconds);
            idleGeometry += geometryPointsBuilt + inkRebuilds;
        }
        tool = 1;
        const double left = pageLeft(0), top = header() + topOf(0) - doc()->scroll;
        down(left + 280, top + 250, false, .5, true);
        for (int frame = 0; frame < 150; ++frame) {
            for (int j = 0; j < 8; ++j) {
                const double t = (frame * 8 + j) * .025;
                move(left + 200 + std::cos(t) * 80, top + 250 + std::sin(t) * 60, .5 + .3 * std::sin(t),
                     true);
            }
            invalidate();
            paint();
            writing.push_back(lastPaintMilliseconds);
            maxLiveGeometry = std::max(maxLiveGeometry, geometryPointsBuilt);
            maxBoundsPoints = std::max(maxBoundsPoints, liveBoundsPointsVisited);
            rebuiltDuringWriting += inkRebuilds;
        }
        finishGesture();
        invalidate();
        paint();
        const double commitMs = lastPaintMilliseconds;
        const size_t commitGeometry = geometryPointsBuilt;
        inkValid = false;
        invalidate();
        paint(); // Synchronize tiles after the newly committed stroke before measuring reuse.
        // Exercise the same viewport changes used by both scrolling animations.
        // Existing stroke geometry must be reused even though the visible layer moves.
        std::vector<double> scrolling;
        size_t scrollGeometry = 0;
        const size_t rastersBeforeScroll = inkTiles.updates;
        for (int frame = 0; frame < 60; ++frame) {
            doc()->scroll = 120 * (1 - std::cos(frame * .1));
            clampScroll();
            invalidate();
            paint();
            scrolling.push_back(lastPaintMilliseconds);
            scrollGeometry += geometryPointsBuilt;
        }
        auto percentile = [](std::vector<double> values) {
            std::sort(values.begin(), values.end());
            return values[size_t((values.size() - 1) * .95)];
        };
        const double idleP95 = percentile(idle), writingP95 = percentile(writing),
                     scrollP95 = percentile(scrolling);
        const size_t scrollRasters = inkTiles.updates - rastersBeforeScroll;
        // More than the old 512-entry limit, using half-page-wide mouse strokes.
        std::vector<Stroke> dense;
        for (int i = 0; i < 768; ++i) {
            Stroke stroke{++nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 1.5, {}};
            for (int j = 0; j < 24; ++j)
                stroke.points.push_back({45 + j * 14.0, 50 + (i % 48) * 13.0 + std::sin(j * .5 + i) * 6, 1.5});
            dense.push_back(std::move(stroke));
        }
        doc()->history.reset(std::move(dense));
        doc()->scroll = 0;
        inkValid = false;
        invalidate();
        paint();
        doc()->scroll = 160;
        invalidate();
        paint();
        const auto denseBefore = inkTiles.updates;
        std::vector<double> denseFrames;
        for (int frame = 0; frame < 24; ++frame) {
            doc()->scroll = 80 * (1 - std::cos(frame * .3));
            invalidate();
            paint();
            denseFrames.push_back(lastPaintMilliseconds);
        }
        const double denseP95 = percentile(denseFrames);
        const auto denseUpdates = inkTiles.updates - denseBefore;
        const bool ok = inkTarget && liveTarget && idleGeometry == 0 && rebuiltDuringWriting == 0 &&
                        maxLiveGeometry <= 32 && maxBoundsPoints <= 8 && commitGeometry < 1600 && writingP95 < 100 && commitMs < 500 &&
                        scrollGeometry == 0 && scrollRasters == 0 && scrollP95 < 100 &&
                        inkTiles.bytes <= InkTiles::budget && denseUpdates == 0 && denseP95 < 33;
        std::ofstream report("performance-results.json");
        report << "{\n  \"passed\": " << (ok ? "true" : "false") << ",\n  \"seeded_points\": 12800,\n"
               << "  \"new_samples\": 1200,\n  \"initial_ms\": " << initialMs
               << ",\n  \"idle_p95_ms\": " << idleP95 << ",\n  \"writing_p95_ms\": " << writingP95
               << ",\n  \"commit_ms\": " << commitMs << ",\n  \"idle_geometry_work\": " << idleGeometry
               << ",\n  \"completed_layer_rebuilds_during_writing\": " << rebuiltDuringWriting
               << ",\n  \"max_new_geometry_points_per_frame\": " << maxLiveGeometry
               << ",\n  \"max_live_bounds_points_per_frame\": " << maxBoundsPoints
               << ",\n  \"commit_geometry_points\": " << commitGeometry
               << ",\n  \"scrolling_p95_ms\": " << scrollP95
               << ",\n  \"scrolling_geometry_points\": " << scrollGeometry
               << ",\n  \"scrolling_raster_builds\": " << scrollRasters
               << ",\n  \"ink_tile_bytes\": " << inkTiles.bytes
               << ",\n  \"dense_strokes\": 768,\n  \"dense_scroll_p95_ms\": " << denseP95
               << ",\n  \"dense_scroll_tile_updates\": " << denseUpdates << "\n}\n";
        sessions.clear();
        active = -1;
        return ok;
    }
    void cancelGesture() {
        stopInertia();
        endDriverPan();
        preciseContactPan = false;
        verticalContactPan = false;
        contactPanAxis.reset();
        penContact.end();
        mouseContact = false;
        middlePan = false;
        activePointer = 0;
        gesture = Gesture::None;
        gesturePage = -1;
        erased.clear();
        shapes.clear();
        invalidate();
    }
    void finishInterruptedInput() {
        // A lost capture/deactivation can happen before pen-up. Preserve the
        // samples/edits already received; explicit Esc still cancels normally.
        if (doc()) doc()->reader.linkTicket = 0;
        if (gesture != Gesture::None) finishGesture();
        cancelGesture();
        spacePanHeld = altWheelZoomed = penTemporaryEraser = penNear = false;
        pinchDistance = 0;
        lastPenInput = -1e12;
        if (GetCapture() == window) ReleaseCapture();
    }
    void deleteSelected() {
        if (auto *s = doc(); s && selected && !s->hidden) {
            auto next = s->history.current();
            std::erase_if(next, [&](const Stroke &st) { return st.id == *selected; });
            s->history.commit(std::move(next));
            recoverLater(*s);
            selected.reset();
            shapes.clear();
            invalidate();
        }
    }
    void scroll(double delta, double x, double y, double time = inputTime(),
                bool horizontalMessage = false, bool control = false, bool alt = false, bool shift = false,
                bool precise = false) {
        if (closePrompt) {
            stopInertia();
            return;
        }
        if (!std::isfinite(delta) || delta == 0 || gesture != Gesture::None || y < header())
            return;
        const auto action = wheelAction(horizontalMessage, control, alt, shift);
        if (sidebarWidth() && x < sidebarWidth() && action == WheelAction::Vertical && !precise) {
            stopInertia();
            doc()->reader.offset() -= delta * 86;
            visibleRows();
            hover(x, y);
            requestThumbnail();
            invalidate();
            return;
        }
        if (toolbarContains(x, y) && action == WheelAction::Vertical) {
            stopInertia();
            auto r = toolbar();
            panelScroll = std::clamp(panelScroll - delta * 36, 0.0,
                                     std::max(0.0, toolbarContentHeight() - double(r.bottom - r.top)));
            updateTooltips();
            invalidate();
            return;
        }
        if (action == WheelAction::Zoom) {
            endDriverPan();
            stopInertia();
            if (doc() && !doc()->loading) {
                setScale(doc()->scale * std::pow(1.1, std::clamp(delta, -24.0, 24.0)));
                altWheelZoomed = alt;
            }
            return;
        }
        if (auto *s = doc(); s && !s->loading && gesture == Gesture::None && delta != 0) {
            if (precise) {
                const double distance = (action == WheelAction::Horizontal && horizontalMessage ? delta : -delta) * 90;
                if (action == WheelAction::Horizontal) driverHorizontalTarget.reset();
                driverPan(action == WheelAction::Horizontal ? distance : 0,
                          action == WheelAction::Vertical ? distance : 0, time);
                return;
            }
            endDriverPan();
            const bool animating = scrolling();
            momentum.stop();
            horizontalMomentum.stop();
            if (action == WheelAction::Horizontal)
                horizontalWheel.add((horizontalMessage ? delta : -delta) * 90, time);
            else
                wheel.add(-delta * 90, time);
            // Repeated wheel messages must not reset the running timer and starve frames.
            if (!animating)
                SetTimer(window, 2, 16, nullptr);
        }
    }
    bool legacyScroll(bool horizontal, WPARAM request, LPARAM control, double time = inputTime()) {
        // Wacom/legacy gesture drivers can send scroll-bar commands without a visible scroll bar.
        // Never treat a child scrollbar's notifications as canvas navigation.
        if (control || !doc() || doc()->loading || closePrompt || panel || gesture != Gesture::None)
            return false;
        const unsigned command = LOWORD(request);
        const bool precise = driverPanActive || recentPenInput(time);
        double distance{};
        const double viewport = horizontal ? width() - sidebarWidth() - 148 : bodyHeight();
        switch (command) {
        case SB_THUMBPOSITION:
        case SB_THUMBTRACK: {
            if (!horizontal) return false;
            SCROLLINFO info{sizeof(info), SIF_TRACKPOS};
            if (!GetScrollInfo(window, SB_HORZ, &info)) return false;
            stopInertia();
            const double position = (command == SB_THUMBTRACK ? info.nTrackPos : HIWORD(request)) / dpi();
            if (precise) {
                const double delta = position - driverHorizontalTarget.value_or(doc()->horizontal);
                driverHorizontalTarget = position;
                driverPan(delta, 0, time);
                return true;
            }
            doc()->horizontal = position;
            clampScroll();
            rememberView();
            requestPage();
            invalidate();
            return true;
        }
        case SB_LINELEFT: distance = precise ? -1 / dpi() : -36; break;
        case SB_LINERIGHT: distance = precise ? 1 / dpi() : 36; break;
        case SB_PAGELEFT: distance = -viewport * .9; break;
        case SB_PAGERIGHT: distance = viewport * .9; break;
        case SB_LEFT:
        case SB_RIGHT: {
            stopInertia();
            auto &position = horizontal ? doc()->horizontal : doc()->scroll;
            position = command == SB_LEFT ? 0 : 1e12;
            clampScroll();
            rememberView();
            requestPage();
            invalidate();
            return true;
        }
        case SB_ENDSCROLL:
            // Pen drivers may end each native scroll command while the same
            // side-button drag continues. Release/pointer reentry ends its lock.
            if (!precise) endDriverPan();
            return true;
        default:
            return false;
        }
        if (precise) {
            if (horizontal) driverHorizontalTarget.reset();
            driverPan(horizontal ? distance : 0, horizontal ? 0 : distance, time);
            return true;
        }
        const bool animating = scrolling();
        momentum.stop();
        horizontalMomentum.stop();
        if (horizontal) horizontalWheel.add(distance, time);
        else wheel.add(distance, time);
        if (!animating) SetTimer(window, 2, 16, nullptr);
        return true;
    }
    bool zoomGesture(const GESTUREINFO &info) {
        if (info.dwID != GID_ZOOM) return false;
        const auto distance = info.ullArguments;
        if (!doc() || doc()->loading || closePrompt || panel || gesture != Gesture::None || !distance) {
            pinchDistance = 0;
            return true;
        }
        if ((info.dwFlags & GF_BEGIN) || !pinchDistance || info.dwInstanceID != pinchInstance) {
            stopInertia();
            pinchDistance = distance;
            pinchInstance = info.dwInstanceID;
        } else {
            const double ratio = double(distance) / double(pinchDistance);
            POINT center{info.ptsLocation.x, info.ptsLocation.y};
            ScreenToClient(window, &center);
            const Point anchor{center.x / dpi(), center.y / dpi(), 0};
            if (anchor.x >= 0 && anchor.x <= width() && anchor.y >= header() && anchor.y <= height())
                setScale(doc()->scale * ratio, anchor);
            pinchDistance = distance;
        }
        if (info.dwFlags & GF_END) pinchDistance = 0;
        return true;
    }
    void result(std::shared_ptr<Result> r) {
        RuntimeStage stage(RuntimeThread::Ui, "ui.pdf-result");
        auto i = std::find_if(sessions.begin(), sessions.end(),
                              [&](const Session &s) { return s.id == r->document; });
        if (i == sessions.end()) {
            if (!r->document && !r->error.empty())
                MessageBoxW(window, r->error.c_str(), L"引擎初始化", MB_OK | MB_ICONERROR);
            return;
        }
        if (r->type == Result::Type::Password) {
            const auto id = i->id;
            const auto path = i->path;
            const bool submitted = requestPassword(window, path.filename().wstring(), !r->error.empty(),
                [&](std::wstring_view secret) { engine->open(id, path, secret); });
            if (!submitted) {
                auto found = std::find_if(sessions.begin(), sessions.end(), [=](const Session &s) { return s.id == id; });
                if (found != sessions.end()) {
                    int n = int(found - sessions.begin());
                    sessions.erase(found);
                    if (active == n) active = std::min(n, int(sessions.size()) - 1);
                    else if (active > n) --active;
                    notice.clear();
                    layout();
                }
            }
            return;
        }
        if (r->type == Result::Type::Exported || r->type == Result::Type::Printed ||
            r->type == Result::Type::OutputError) {
            i->outputBusy = false;
            if (r->type == Result::Type::OutputError)
                MessageBoxW(window, r->error.c_str(), L"打印或导出失败", MB_ICONWARNING);
            else
                showToast(r->type == Result::Type::Printed ? L"已提交打印任务" : L"无批注副本已导出");
            return;
        }
        auto &nav = i->reader;
        if (r->type == Result::Type::Link) {
            if (!nav.linkTicket || r->navigationTicket != nav.linkTicket) return;
            nav.linkTicket = 0;
            if (&*i != doc() || presentationPaused() || gesture != Gesture::None || closePrompt ||
                i->closing || windowMoving || panel) return;
            if (r->destination.page >= 0)
                jump(r->destination);
            else if (webLinkAllowed(r->url)) {
                if (!smoke && INT_PTR(ShellExecuteW(window, L"open", r->url.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                    showToast(L"无法打开默认浏览器", true);
            } else if (!r->error.empty())
                showToast(r->error, true);
            return;
        }
        if (r->type == Result::Type::Thumbnail) {
            if (!nav.thumbnailTicket || r->navigationTicket != nav.thumbnailTicket) return;
            nav.pendingThumbnail = -1;
            nav.thumbnailTicket = 0;
            int page = r->bitmap.page;
            i->thumbnails[page] = {std::move(r->bitmap), {}};
            // Keep a bounded neighborhood, including failed previews so they do not spin.
            while (i->thumbnails.size() > ReaderNavigation::thumbnailLimit) {
                auto lo = i->thumbnails.begin(), hi = std::prev(i->thumbnails.end());
                i->thumbnails.erase(page - lo->first > hi->first - page ? lo : hi);
            }
            if (&*i == doc() && !presentationPaused()) {
                requestThumbnail();
                invalidate();
            }
            return;
        }
        if (r->renderTicket && r->renderTicket != i->pendingTicket)
            return;
        if (r->type == Result::Type::Text) {
            if (r->textTicket != i->textTicket)
                return;
            const bool search = i->pendingSearch;
            i->pendingText = -1;
            if (r->text) {
                if (i->selectionPage >= 0 && r->textPage == i->selectionEnd && i->selectionLast < 0)
                    i->selectionLast = r->text->nearest(i->selectionTip);
                if (!search || i->selects(r->textPage) || std::abs(r->textPage - i->page) <= 2)
                    i->textCache[r->textPage] = std::move(r->text);
                size_t pinned = i->selectionPage >= 0 ? size_t(std::abs(i->selectionEnd - i->selectionPage)) : 0;
                while (i->textCache.size() > 8 + pinned) {
                    auto victim = i->textCache.end();
                    int farthest = -1;
                    for (auto entry = i->textCache.begin(); entry != i->textCache.end(); ++entry) {
                        if (i->selects(entry->first) || entry->first == r->textPage)
                            continue;
                        int distance = std::abs(entry->first - i->page);
                        if (distance > farthest) { victim = entry; farthest = distance; }
                    }
                    if (victim == i->textCache.end())
                        break;
                    i->textCache.erase(victim);
                }
            } else
                i->textErrors.insert(r->textPage);
            if (search) {
                if (!r->error.empty())
                    ++i->searchSkipped;
                const size_t available = 2000 - i->matches.size();
                if (r->matches.size() > available)
                    r->matches.resize(available);
                i->matches.insert(i->matches.end(), std::make_move_iterator(r->matches.begin()),
                                  std::make_move_iterator(r->matches.end()));
                i->searchLimited = i->matches.size() >= 2000;
                i->searchPage = r->textPage + 1;
                if (&*i == doc() && searchVisible && i->searchIndex < 0 && !i->matches.empty())
                    navigateSearch(1);
            }
            if (&*i == doc()) {
                requestText();
                invalidate();
            }
            return;
        }
        if (r->type == Result::Type::Opened) {
            i->loading = false;
            i->pages = std::move(r->info.pages);
            nav.chapters = std::move(r->info.chapters);
            nav.external = std::move(r->info.notes);
            i->printAllowed = r->info.printAllowed;
            nav.limited = r->info.outlineLimited;
            nav.rebuild();
            if (storage) {
                nav.marks = storage->readBookmarks(i->path);
                std::erase_if(nav.marks, [&](Bookmark m) { return m.page >= int(i->pages.size()); });
            }
            i->history.reset(std::move(r->info.strokes));
            i->sourceStamp = r->info.sourceStamp;
            i->sourceSize = r->info.sourceSize;
            rememberRecent(i->path);
            if (storage)
                if (auto view = storage->readView(i->path)) {
                    i->page = std::min(view->page, int(i->pages.size()) - 1);
                    i->scale = view->scale;
                    i->scroll = view->scroll;
                    i->horizontal = view->horizontal;
                    i->fit = view->fit;
                    i->hidden = view->hidden;
                    i->rotation = view->rotation;
                    i->spread = view->spread;
                    i->whole = view->whole;
                }
            if (storage) {
                if (auto recovered = storage->read(i->path)) {
                    if (recovered->sourceStamp == i->sourceStamp && recovered->sourceSize == i->sourceSize) {
                        History previous;
                        previous.reset(recovered->strokes);
                        if (previous.fingerprint() != i->history.saved &&
                            MessageBoxW(window, L"发现此 PDF 上次未保存的笔记，是否恢复？", L"恢复笔记",
                                        MB_YESNO | MB_ICONQUESTION) == IDYES)
                            i->history.commit(std::move(recovered->strokes));
                    } else {
                        i->preserveRecovery = true;
                        MessageBoxW(window,
                                    L"发现恢复记录，但原 PDF "
                                    L"已发生变化。旧记录将保留；请先核对文件。当前新笔记请手动保存。",
                                    L"恢复记录", MB_OK | MB_ICONINFORMATION);
                    }
                }
            }
            for (const auto &st : i->history.current())
                nextStroke = std::max(nextStroke, st.id);
            notice = L"";
            layout();
        } else if (r->type == Result::Type::Rendered) {
            i->pending = -1;
            i->pendingTicket = 0;
            if (std::abs(std::clamp(i->scale * dpi(), .1, 4.0) - r->bitmap.scale) < .005) {
                int page = r->bitmap.page;
                i->cache[page] = {std::move(r->bitmap), {}};
            }
            evict();
            requestPage();
            invalidate();
        } else if (r->type == Result::Type::Saved) {
            i->saving = false;
            i->history.saved = r->saveFingerprint;
            if (storage && i->path != r->path) {
                storage->erase(i->path);
                nav.marks = storage->readBookmarks(r->path);
                std::erase_if(nav.marks, [&](Bookmark m) { return m.page >= int(i->pages.size()); });
            }
            i->path = r->path;
            rememberRecent(i->path);
            i->sourceStamp = r->sourceStamp;
            i->sourceSize = r->sourceSize;
            i->preserveRecovery = false;
            recoverLater(*i);
            i->cache.clear();
            i->pending = -1;
            i->pendingTicket = 0;
            notice = i->history.dirty() ? L"已保存，仍有新的修改。" : L"已保存到 PDF";
            bool closing = i->closing;
            i->closing = false;
            if (closing) {
                int index = int(i - sessions.begin());
                closeDocument(index);
                if (quitting)
                    closeWindow();
            } else {
                requestPage();
                invalidate();
            }
        } else {
            if (i->loading && i->fromRecent && missingFile(i->path)) {
                const auto path = i->path;
                const int index = int(i - sessions.begin());
                sessions.erase(i);
                if (active == index)
                    active = sessions.empty() ? -1 : std::min(index, int(sessions.size() - 1));
                else if (active > index)
                    --active;
                notice.clear();
                forgetRecent(path);
                layout();
                return;
            }
            i->saving = false;
            i->closing = false;
            i->pending = -1;
            i->pendingTicket = 0;
            quitting = false;
            notice = L"操作失败，笔记仍保留在内存中。";
            MessageBoxW(window, r->error.c_str(), L"InkHorn", MB_OK | MB_ICONERROR);
            if (i->loading) {
                int n = int(i - sessions.begin());
                sessions.erase(i);
                active = sessions.empty() ? -1 : std::min(n, int(sessions.size() - 1));
                layout();
            }
            invalidate();
        }
    }
    void closePanel() {
        recordingShortcut = -1;
        settingsTouch = 0;
        const bool saveSettings = panel && (panelKind == PanelKind::Tool || panelKind == PanelKind::Color);
        mergeSource = nullptr;
        mergeInsert = -1;
        fileDragCommand = 0;
        fileDragPointer = 0;
        if (panel) {
            auto closing = panel;
            panel = nullptr;
            popupDragging = false;
            colorDrag = 0;
            DestroyWindow(closing);
            popupBrush.Reset();
            popupTarget.Reset();
            if (popupDC && popupOldBitmap)
                SelectObject(popupDC, popupOldBitmap);
            if (popupBitmap)
                DeleteObject(popupBitmap);
            if (popupDC)
                DeleteDC(popupDC);
            popupDC = nullptr;
            popupBitmap = nullptr;
            popupOldBitmap = nullptr;
        }
        if (saveSettings)
            persistSettings();
        invalidate();
    }
    void chooseColor(int index) {
        customColorIndex = index;
        draftColor = colorHsv(palette[index]);
        draftHex = colorHex(palette[index]);
        hexFocused = hexSelected = false;
        openPopup(PanelKind::Color);
    }
    double popupWidth() const {
        if (panelKind == PanelKind::Settings)
            return std::min(680.0, width() - 24);
        return panelKind == PanelKind::Tool
                   ? 232
                   : (panelKind == PanelKind::Files ? std::min(420.0, width() - 24) : 328);
    }
    double popupHeight() const {
        if (panelKind == PanelKind::Settings)
            return std::min(650.0, height() - 24);
        if (panelKind == PanelKind::Color)
            return 320;
        if (panelKind == PanelKind::Functions || panelKind == PanelKind::Files)
            return std::min(menuHeight() + 32, std::max(160.0, bodyHeight() - 16));
        return tool == 5 ? 376 : (tool == 3 ? 220 : 280);
    }
    void commitCustomColor() {
        Color c;
        if (hexFocused && !parseColorHex(draftHex, c)) {
            MessageBeep(MB_ICONWARNING);
            return;
        }
        if (hexFocused)
            draftColor = colorHsv(c);
        palette[customColorIndex] = hsvColor(draftColor);
        colors[tool] = palette[customColorIndex];
        if (tool == 4)
            colors[tool].a = 72;
        openPanel();
        persistSettings();
        invalidate();
    }
    void colorPointer(double x, double y, bool down) {
        if (down) {
            colorDrag = 0;
            if (x >= 24 && x <= 260 && y >= 64 && y <= 214)
                colorDrag = 1;
            else if (x >= 270 && x <= 312 && y >= 58 && y <= 220)
                colorDrag = 2;
            else if (x >= 24 && x <= 176 && y >= 246 && y <= 286) {
                hexFocused = true;
                hexSelected = true;
                InvalidateRect(panel, nullptr, FALSE);
                return;
            } else if (x >= 228 && x <= 304 && y >= 246 && y <= 286) {
                commitCustomColor();
                return;
            } else if (x >= 24 && x <= 48 && y >= 18 && y <= 46) {
                openPanel();
                return;
            }
        }
        if (colorDrag == 1) {
            draftColor.saturation = std::clamp((x - 24) / 236, 0.0, 1.0);
            draftColor.value = 1 - std::clamp((y - 64) / 150, 0.0, 1.0);
        } else if (colorDrag == 2)
            draftColor.hue = std::clamp((y - 64) / 150, 0.0, 1.0) * 359.999;
        else
            return;
        hexFocused = hexSelected = false;
        draftHex = colorHex(hsvColor(draftColor));
        if (panel)
            InvalidateRect(panel, nullptr, FALSE);
    }
    void paintColor(ID2D1RenderTarget *rt, ID2D1SolidColorBrush *b) {
        auto set = [&](Color c) { b->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f)); };
        auto text = [&](const std::wstring &label, D2D1_RECT_F box, Color c, bool compact = false) {
            set(c);
            rt->DrawTextW(label.c_str(), UINT32(label.size()), compact ? smallFormat.Get() : format.Get(),
                          box, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
        };
        icons.draw(rt, 12, D2D1::RectF(22, 22, 44, 44), Theme::text);
        text(customColorIndex == 7 ? L"自定义颜色" : L"修改预设颜色", D2D1::RectF(48, 25, 300, 49),
             Theme::text);
        const auto square = D2D1::RoundedRect(D2D1::RectF(24, 64, 260, 214), 12, 12);
        const auto hue = hsvColor({draftColor.hue, 1, 1});
        set(hue);
        rt->FillRoundedRectangle(square, b);
        auto gradient = [&](const std::vector<D2D1_GRADIENT_STOP> &stops, D2D1_POINT_2F start,
                            D2D1_POINT_2F end, D2D1_ROUNDED_RECT area) {
            ComPtr<ID2D1GradientStopCollection> collection;
            ComPtr<ID2D1LinearGradientBrush> brush;
            if (SUCCEEDED(rt->CreateGradientStopCollection(stops.data(), UINT32(stops.size()), D2D1_GAMMA_2_2,
                                                           D2D1_EXTEND_MODE_CLAMP, &collection)) &&
                SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(start, end),
                                                        collection.Get(), &brush)))
                rt->FillRoundedRectangle(area, brush.Get());
        };
        gradient({{0, D2D1::ColorF(1, 1, 1, 1)}, {1, D2D1::ColorF(1, 1, 1, 0)}}, D2D1::Point2F(24, 64),
                 D2D1::Point2F(260, 64), square);
        gradient({{0, D2D1::ColorF(0, 0, 0, 0)}, {1, D2D1::ColorF(0, 0, 0, 1)}}, D2D1::Point2F(24, 64),
                 D2D1::Point2F(24, 214), square);
        std::vector<D2D1_GRADIENT_STOP> spectrum;
        for (int i = 0; i <= 6; ++i) {
            const auto c = hsvColor({double(i) * 60, 1, 1});
            spectrum.push_back({i / 6.f, D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f)});
        }
        gradient(spectrum, D2D1::Point2F(290, 64), D2D1::Point2F(290, 214),
                 D2D1::RoundedRect(D2D1::RectF(284, 64, 296, 214), 6, 6));
        const auto location =
            D2D1::Point2F(float(24 + draftColor.saturation * 236), float(64 + (1 - draftColor.value) * 150));
        set({255, 255, 255, 255});
        rt->DrawEllipse(D2D1::Ellipse(location, 6, 6), b, 2);
        set({55, 65, 85, 255});
        rt->DrawEllipse(D2D1::Ellipse(location, 7.5f, 7.5f), b, .8f);
        const float yy = float(64 + draftColor.hue / 360 * 150);
        set({255, 255, 255, 255});
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(290, yy), 10, 10), b);
        set(hue);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(290, yy), 7, 7), b);
        text(L"HEX", D2D1::RectF(26, 226, 100, 244), Theme::muted, true);
        set(Theme::inset);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(24, 246, 176, 286), 12, 12), b);
        if (hexFocused) {
            set(hexSelected ? Color{225, 233, 249, 255} : Theme::accent);
            if (hexSelected)
                rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(36, 254, 132, 279), 5, 5), b);
            else
                rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(24, 246, 176, 286), 12, 12), b, 1);
        }
        text(draftHex, D2D1::RectF(38, 256, 166, 283), Theme::text);
        set(hsvColor(draftColor));
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(200, 266), 13, 13), b);
        set(Theme::accent);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(228, 246, 304, 286), 13, 13), b);
        text(L"完成", D2D1::RectF(252, 256, 298, 284), {255, 255, 255, 255});
    }
    bool popupKey(WPARAM key) {
        if (!panel || panelKind == PanelKind::Tool)
            return false;
        if (panelKind == PanelKind::Settings) {
            if (recordingShortcut >= 0 && (GetKeyState(VK_MENU) < 0 || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)) {
                settingsFeedback = L"自定义按键请使用 Ctrl / Shift；Alt+滚轮用于缩放";
                InvalidateRect(panel, nullptr, FALSE);
                return true;
            }
            if (recordingShortcut >= 0)
                return recordShortcut(pressedChord(key));
            if (key == VK_LEFT || key == VK_RIGHT || key == VK_TAB) {
                const int direction = key == VK_LEFT || (key == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? -1 : 1;
                settingsTab = (settingsTab + 3 + direction) % 3;
                settingsFeedback.clear();
                buildSettings();
                InvalidateRect(panel, nullptr, FALSE);
                return true;
            }
        }
        if (panelKind == PanelKind::Color) {
            if (key == VK_ESCAPE)
                openPanel();
            else if (key == VK_RETURN)
                commitCustomColor();
            else if (key == VK_BACK && hexFocused) {
                if (hexSelected)
                    draftHex.clear();
                else if (!draftHex.empty())
                    draftHex.pop_back();
                hexSelected = false;
                InvalidateRect(panel, nullptr, FALSE);
            } else if (key == 'A' && GetKeyState(VK_CONTROL) < 0 && hexFocused) {
                hexSelected = true;
                InvalidateRect(panel, nullptr, FALSE);
            } else if (key == 'V' && GetKeyState(VK_CONTROL) < 0 && hexFocused && OpenClipboard(window)) {
                auto data = GetClipboardData(CF_UNICODETEXT);
                const auto *value = data ? static_cast<const wchar_t *>(GlobalLock(data)) : nullptr;
                if (value) {
                    const size_t limit = std::min<size_t>(9, GlobalSize(data) / sizeof(wchar_t));
                    size_t length = 0;
                    while (length < limit && value[length])
                        ++length;
                    Color parsed;
                    if (parseColorHex(std::wstring(value, length), parsed)) {
                        draftColor = colorHsv(parsed);
                        draftHex = colorHex(parsed);
                        hexSelected = false;
                    } else
                        MessageBeep(MB_ICONWARNING);
                    GlobalUnlock(data);
                }
                CloseClipboard();
                InvalidateRect(panel, nullptr, FALSE);
            }
            return true;
        }
        if (key == VK_ESCAPE) {
            closePanel();
            return true;
        }
        if (key == VK_RETURN) {
            if (menuFocus >= 0 && size_t(menuFocus) < menuRows.size() &&
                menuRows[size_t(menuFocus)].enabled && !menuRows[size_t(menuFocus)].heading) {
                if (panelKind == PanelKind::Settings)
                    settingsCommand(menuRows[size_t(menuFocus)].command);
                else
                    runCommand(menuRows[size_t(menuFocus)].command);
            }
            return true;
        }
        if (key == VK_UP || key == VK_DOWN) {
            const int count = int(menuRows.size()), direction = key == VK_DOWN ? 1 : -1;
            for (int i = 0; i < count; ++i) {
                menuFocus = (menuFocus + count + direction) % count;
                if (menuRows[size_t(menuFocus)].enabled && !menuRows[size_t(menuFocus)].heading)
                    break;
            }
            menuHover = menuFocus;
            double top = 0;
            for (int i = 0; i < menuFocus; ++i)
                top += menuRowHeight(menuRows[size_t(i)]);
            const double bottom = top + menuRowHeight(menuRows[size_t(menuFocus)]);
            if (top < menuScroll)
                menuScroll = top;
            if (bottom > menuScroll + menuBottom() - menuTop())
                menuScroll = bottom - (menuBottom() - menuTop());
            InvalidateRect(panel, nullptr, FALSE);
            return true;
        }
        return panelKind == PanelKind::Settings; // Settings consume keys instead of editing the document behind them.
    }
    D2D1_RECT_F popupTrack() const {
        return D2D1::RectF(176, 52, 188, tool == 5 ? 326.f : (tool == 3 ? 164.f : 230.f));
    }
    std::pair<double, double> widthRange() const {
        return tool == 3 ? std::pair{4.0, 80.0} : (tool == 4 ? std::pair{2.0, 32.0} : std::pair{.25, 8.0});
    }
    void movePanelSlider(double y) {
        const auto r = popupTrack();
        const auto [lo, hi] = widthRange();
        const double value = std::clamp((r.bottom - y) / (r.bottom - r.top), 0.0, 1.0);
        // Logarithmic travel gives thin pens more usable adjustment space.
        widths[tool] = lo * std::pow(hi / lo, value);
        if (panel)
            InvalidateRect(panel, nullptr, FALSE);
        invalidate();
    }
    void panelInput(double x, double y, bool right = false) {
        if (panelKind == PanelKind::Settings) {
            if (right) return;
            if (x >= popupWidth() - 76 && x <= popupWidth() - 24 && y >= 24 && y <= 56) {
                closePanel();
                return;
            }
            if (x >= 24 && x < 24 + 3 * 142 && y >= 92 && y <= 128) {
                recordingShortcut = -1;
                settingsTab = int((x - 24) / 142);
                settingsFeedback.clear();
                buildSettings();
                InvalidateRect(panel, nullptr, FALSE);
                return;
            }
            const int index = menuHit(x, y);
            if (index >= 0) {
                menuFocus = index;
                settingsCommand(menuRows[size_t(index)].command);
            }
            return;
        }
        if (panelKind == PanelKind::Functions || panelKind == PanelKind::Files) {
            const int index = menuHit(x, y);
            if (index >= 0)
                runCommand(menuRows[size_t(index)].command);
            return;
        }
        if (panelKind == PanelKind::Color) {
            colorPointer(x, y, true);
            return;
        }
        const auto track = popupTrack();
        if (!right && x >= 158 && x <= 208 && y >= track.top - 14 && y <= track.bottom + 14) {
            popupDragging = true;
            movePanelSlider(y);
            return;
        }
        if (tool != 3)
            for (int i = 0; i < 8; ++i) {
                const double cx = 46 + (i % 2) * 54, cy = 62 + (i / 2) * 42;
                if (std::hypot(x - cx, y - cy) > 19)
                    continue;
                if (i == 7 || right)
                    chooseColor(i);
                else {
                    colors[tool] = palette[i];
                    if (tool == 4)
                        colors[tool].a = 72;
                }
                if (panel)
                    InvalidateRect(panel, nullptr, FALSE);
                persistSettings();
                invalidate();
                return;
            }
        if (tool == 5 && !right)
            for (int i = 0; i < 4; ++i) {
                const double xx = 24 + (i % 2) * 54, yy = 266 + (i / 2) * 42;
                if (x < xx || x > xx + 44 || y < yy || y > yy + 36)
                    continue;
                const Kind choices[] = {Kind::Rectangle, Kind::Ellipse, Kind::Line, Kind::Arrow};
                shapeKind = choices[i];
                InvalidateRect(panel, nullptr, FALSE);
                persistSettings();
                invalidate();
                return;
            }
    }
    void paintPanel() {
        if (!panel || !popupTarget || !popupDC)
            return;
        auto *rt = popupTarget.Get();
        auto *b = popupBrush.Get();
        const float h = float(popupHeight());
        const float w = float(popupWidth());
        auto set = [&](Color c) {
            b->SetColor(D2D1::ColorF(c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f));
        };
        auto rounded = [&](D2D1_RECT_F r, Color c, float radius) {
            set(c);
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), b);
        };
        auto dot = [&](float x, float y, float radius, Color c) {
            set(c);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), radius, radius), b);
        };
        rt->BeginDraw();
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        for (int spread = 7; spread >= 1; --spread)
            rounded(D2D1::RectF(8.f - spread, 10.f - spread, w - 8 + spread, h - 6 + spread), {43, 55, 79, 4},
                    20.f + spread);
        rounded(D2D1::RectF(8, 8, w - 8, h - 8), Theme::surface, 20);
        if (menuPanel())
            paintMenu(rt, b);
        else if (panelKind == PanelKind::Color)
            paintColor(rt, b);
        else {
            const wchar_t *titles[] = {L"指针", L"笔 1", L"笔 2", L"橡皮", L"荧光笔", L"形状"};
            set({96, 107, 128, 255});
            rt->DrawTextW(titles[tool], UINT32(wcslen(titles[tool])), smallFormat.Get(),
                          D2D1::RectF(26, 20, 180, 42), b);
            Color current = tool == 3 ? Color{113, 124, 145, 255} : colors[tool];
            current.a = 255;
            if (tool != 3)
                for (int i = 0; i < 8; ++i) {
                    const float x = 46.f + (i % 2) * 54, y = 62.f + (i / 2) * 42;
                    const auto c = palette[i];
                    const bool selectedColor = current.r == c.r && current.g == c.g && current.b == c.b;
                    if (selectedColor) {
                        dot(x, y, 19, tintSurface(c, .24));
                        dot(x, y, 16.5f, {255, 255, 255, 255});
                    }
                    dot(x, y, 14, c);
                    if (i == 7) {
                        set(int(c.r) * 299 + int(c.g) * 587 + int(c.b) * 114 > 145000
                                ? Color{55, 64, 80, 255}
                                : Color{255, 255, 255, 255});
                        rt->DrawLine(D2D1::Point2F(x - 4, y), D2D1::Point2F(x + 4, y), b, 1.5f,
                                     roundStyle.Get());
                        rt->DrawLine(D2D1::Point2F(x, y - 4), D2D1::Point2F(x, y + 4), b, 1.5f,
                                     roundStyle.Get());
                    }
                }
            const auto track = popupTrack();
            const auto [lo, hi] = widthRange();
            const float position =
                float(std::clamp(std::log(widths[tool] / lo) / std::log(hi / lo), 0.0, 1.0));
            const float yy = track.bottom - position * (track.bottom - track.top);
            rounded(D2D1::RectF(track.left, track.top - 6, track.right, track.bottom + 6),
                    {237, 241, 247, 255}, 6);
            rounded(D2D1::RectF(track.left, yy - 6, track.right, track.bottom + 6), tintSurface(current, .36),
                    6);
            dot(182, yy + 2, 15, {51, 70, 100, 12});
            dot(182, yy, 14, {255, 255, 255, 255});
            dot(182, yy, 10.5f, current);
            dot(179, yy - 3, 2, {255, 255, 255, 75});
            if (tool == 5)
                for (int i = 0; i < 4; ++i) {
                    const float x = 24.f + (i % 2) * 54, y = 266.f + (i / 2) * 42;
                    const Kind choices[] = {Kind::Rectangle, Kind::Ellipse, Kind::Line, Kind::Arrow};
                    const int glyphs[] = {5, 9, 10, 11};
                    rounded(D2D1::RectF(x, y, x + 44, y + 36),
                            shapeKind == choices[i] ? tintSurface(current) : Color{247, 249, 252, 255}, 12);
                    if (!icons.draw(rt, glyphs[i], D2D1::RectF(x + 11, y + 7, x + 33, y + 29), current))
                        toolGlyph(rt, b, roundStyle.Get(), glyphs[i],
                                  D2D1::RectF(x + 11, y + 7, x + 33, y + 29), current);
                }
            // Row five belongs to the two-column color area, alongside the slider.
            const float previewY = tool == 3 ? 112.f : 230.f;
            rounded(D2D1::RectF(26, previewY - 20, 120, previewY + 20), {247, 249, 252, 255}, 18);
            const double previewScale = (tool == 1 || tool == 2 || tool == 5) ? 3.0 : 1.0;
            const float radius = float(std::clamp(widths[tool] * previewScale / 2, .5, 20.0));
            if (tool == 3) {
                set(current);
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(73, previewY), radius, radius), b, 1.7f);
            } else {
                auto preview = current;
                if (tool == 4)
                    preview = tintSurface(current, .5);
                dot(73, previewY, radius, preview);
            }
        }
        if (FAILED(rt->EndDraw()))
            return;
        RECT rect{};
        GetWindowRect(panel, &rect);
        POINT destination{rect.left, rect.top}, source{};
        SIZE size{rect.right - rect.left, rect.bottom - rect.top};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(panel, nullptr, &destination, &size, popupDC, &source, 0, &blend, ULW_ALPHA);
    }
    static LRESULT CALLBACK panelProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto *a = reinterpret_cast<App *>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            a = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(a));
        }
        if (!a)
            return DefWindowProcW(h, m, w, l);
        if (mouseInputMessage(m) && (!a->mouseInput(m) || a->panel != h))
            return 0;
        if (a->diagnostics.message(m, w, l, "panel"))
            a->invalidate();
        switch (m) {
        case WM_SETCURSOR:
            if (!a->smoke)
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(h, &ps);
            a->paintPanel();
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            if (m == WM_LBUTTONDOWN && a->panelKind == PanelKind::Files) {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                a->beginFileDrag(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(), screen);
                return 0;
            }
            a->panelInput(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(), m == WM_RBUTTONDOWN);
            if (a->popupDragging || a->colorDrag)
                SetCapture(h);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (a->fileDragCommand) {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                a->moveFileDrag(screen);
                return 0;
            }
            if (a->menuPanel()) {
                const int index = a->menuHit(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
                if (index != a->menuHover) {
                    a->menuHover = index;
                    InvalidateRect(h, nullptr, FALSE);
                }
            } else if (a->panelKind == PanelKind::Color && a->colorDrag)
                a->colorPointer(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(), false);
            else if (a->popupDragging)
                a->movePanelSlider(GET_Y_LPARAM(l) / a->dpi());
            return 0;
        case WM_LBUTTONUP:
            if (a->fileDragCommand) {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                a->endFileDrag(screen);
                return 0;
            }
            if (a->popupDragging)
                a->movePanelSlider(GET_Y_LPARAM(l) / a->dpi());
            if (a->colorDrag)
                a->colorPointer(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(), false);
            a->popupDragging = false;
            a->colorDrag = 0;
            ReleaseCapture();
            a->persistSettings();
            return 0;
        case WM_CAPTURECHANGED:
            a->fileDragCommand = 0;
            a->fileDragPointer = 0;
            a->popupDragging = false;
            a->colorDrag = 0;
            return 0;
        case WM_MOUSEWHEEL:
            if (a->menuPanel())
                a->popupMenuScroll(-GET_WHEEL_DELTA_WPARAM(w) / 120.0 * 72);
            return 0;
        case WM_POINTERENTER: {
            POINTER_INPUT_TYPE type{};
            if (GetPointerType(GET_POINTERID_WPARAM(w), &type) && type == PT_PEN && !a->mouseContact)
                a->usePenInput();
            return 0;
        }
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP: {
            POINTER_INFO info{};
            if (!GetPointerInfo(GET_POINTERID_WPARAM(w), &info))
                return 0;
            if (info.pointerType == PT_PEN) {
                if (!a->mouseContact || m == WM_POINTERDOWN)
                    a->usePenInput();
                POINTER_PEN_INFO pen{};
                if (GetPointerPenInfo(GET_POINTERID_WPARAM(w), &pen) && a->diagnostics.pen(m, pen, "panel"))
                    a->invalidate();
            }
            POINT p = info.ptPixelLocation;
            ScreenToClient(h, &p);
            if (info.pointerType == PT_TOUCH && a->settingsTouchInput(m, GET_POINTERID_WPARAM(w), p.x / a->dpi(), p.y / a->dpi()))
                return 0;
            if (m == WM_POINTERDOWN) {
                if (a->gesture != Gesture::None)
                    a->finishGesture();
                a->penContact.end();
                a->mouseContact = false;
                a->activePointer = 0;
                POINTER_PEN_INFO pen{};
                const bool right = info.pointerType == PT_PEN &&
                                   GetPointerPenInfo(GET_POINTERID_WPARAM(w), &pen) &&
                                   (pen.penFlags & PEN_FLAG_BARREL) != 0;
                if (!right && a->panelKind == PanelKind::Files) {
                    a->beginFileDrag(p.x / a->dpi(), p.y / a->dpi(), info.ptPixelLocation,
                                     GET_POINTERID_WPARAM(w));
                    return 0;
                }
                a->panelInput(p.x / a->dpi(), p.y / a->dpi(), right);
            } else if (a->fileDragCommand && a->fileDragPointer == GET_POINTERID_WPARAM(w)) {
                if (m == WM_POINTERUP)
                    a->endFileDrag(info.ptPixelLocation);
                else if (info.pointerFlags & POINTER_FLAG_INCONTACT)
                    a->moveFileDrag(info.ptPixelLocation);
                return 0;
            } else if ((info.pointerFlags & POINTER_FLAG_INCONTACT) && a->panelKind == PanelKind::Color &&
                       a->colorDrag)
                a->colorPointer(p.x / a->dpi(), p.y / a->dpi(), false);
            else if ((info.pointerFlags & POINTER_FLAG_INCONTACT) && a->popupDragging)
                a->movePanelSlider(p.y / a->dpi());
            if (m == WM_POINTERUP) {
                a->popupDragging = false;
                a->colorDrag = 0;
                a->persistSettings();
            }
            return 0;
        }
        case WM_POINTERCAPTURECHANGED:
            a->settingsTouch = 0;
            a->fileDragCommand = 0;
            a->fileDragPointer = 0;
            a->popupDragging = false;
            a->colorDrag = 0;
            return 0;
        case WM_SYSKEYDOWN:
            if (w != VK_F10 || GetKeyState(VK_MENU) < 0) break;
            [[fallthrough]];
        case WM_KEYDOWN:
            if (a->popupKey(w))
                return 0;
            if (a->shortcutKey(w))
                return 0;
            if (w == VK_ESCAPE) {
                a->closePanel();
                return 0;
            }
            break;
        case WM_CLOSE:
            a->closePanel();
            return 0;
        case WM_CANCELMODE:
            a->closePanel();
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    }
    void openPanel() {
        openPopup(PanelKind::Tool);
    }
    void openPopup(PanelKind kind, HWND incoming = nullptr) {
        closePanel();
        if (kind == PanelKind::Tool && !configurableTool(tool))
            return;
        panelKind = kind;
        mergeSource = incoming;
        mergeInsert = incoming ? int(sessions.size()) : -1;
        if (kind == PanelKind::Functions || kind == PanelKind::Files)
            buildMenu();
        if (kind == PanelKind::Settings) {
            finishGesture();
            stopInertia();
            SetFocus(window);
            buildSettings();
        }
        auto r = toolbar();
        const double w = popupWidth();
        const bool fromHeader = kind != PanelKind::Tool && kind != PanelKind::Color;
        const double x = fromHeader ? (kind == PanelKind::Files ? fileLeft() - 8 : 2)
                                    : (r.left - w - 8 >= 8 ? r.left - w - 8 : r.right + 8);
        POINT p{int(x * dpi()), int((fromHeader ? header() - 2 : r.top - 8) * dpi())};
        ClientToScreen(window, &p);
        if (kind == PanelKind::Settings) {
            p = {int((width() - w) * dpi() / 2), int((height() - popupHeight()) * dpi() / 2)};
            ClientToScreen(window, &p);
        }
        const SIZE pixels{LONG(std::ceil(w * dpi())), LONG(std::ceil(popupHeight() * dpi()))};
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
            p.x = std::clamp(p.x, monitor.rcWork.left,
                             std::max(monitor.rcWork.left, monitor.rcWork.right - pixels.cx));
            p.y = std::clamp(p.y, monitor.rcWork.top,
                             std::max(monitor.rcWork.top, monitor.rcWork.bottom - pixels.cy));
        }
        // An owned topmost popup can pull its owner in front of the window being dragged.
        // The merge menu has an explicit lifetime in closePanel/clearMergeTarget instead.
        const DWORD popupStyle = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE |
                                 (incoming ? WS_EX_TOPMOST : 0);
        panel = CreateWindowExW(popupStyle, L"InkHornPanel", kind == PanelKind::Settings ? L"设置 — InkHorn" : L"工具设置", WS_POPUP,
                                p.x, p.y, pixels.cx, pixels.cy,
                                incoming ? nullptr : window, nullptr, instance, this);
        if (!panel)
            return;
        popupDC = CreateCompatibleDC(nullptr);
        BITMAPINFO bitmapInfo{};
        bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmapInfo.bmiHeader.biWidth = pixels.cx;
        bitmapInfo.bmiHeader.biHeight = -pixels.cy;
        bitmapInfo.bmiHeader.biPlanes = 1;
        bitmapInfo.bmiHeader.biBitCount = 32;
        bitmapInfo.bmiHeader.biCompression = BI_RGB;
        void *bits = nullptr;
        popupBitmap = CreateDIBSection(popupDC, &bitmapInfo, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (popupDC && popupBitmap)
            popupOldBitmap = SelectObject(popupDC, popupBitmap);
        const auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), float(96 * dpi()),
            float(96 * dpi()));
        const RECT bounds{0, 0, pixels.cx, pixels.cy};
        if (!popupDC || !popupBitmap || FAILED(factory->CreateDCRenderTarget(&properties, &popupTarget)) ||
            FAILED(popupTarget->BindDC(popupDC, &bounds)) ||
            FAILED(popupTarget->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &popupBrush))) {
            closePanel();
            notice = L"无法创建菜单面板。";
            return;
        }
        popupTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        popupTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        paintPanel();
        ShowWindow(panel, smoke ? SW_HIDE : SW_SHOWNOACTIVATE);
        invalidate();
    }
    static LRESULT CALLBACK editProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR data) {
        auto *a = reinterpret_cast<App *>(data);
        if (mouseInputMessage(m) && !a->mouseInput(m))
            return 0;
        if ((m == WM_POINTERENTER || m == WM_POINTERUPDATE || m == WM_POINTERDOWN || m == WM_POINTERUP) &&
            !a->mouseContact) {
            POINTER_INPUT_TYPE type{};
            if (GetPointerType(GET_POINTERID_WPARAM(w), &type) && type == PT_PEN)
                a->usePenInput();
        }
        if (m == WM_SETTEXT)
            ++a->fieldTextWrites;
        if (a->diagnostics.message(m, w, l, "edit"))
            a->invalidate();
        if (m == WM_KEYDOWN && h == a->searchEdit &&
            a->searchKey(w, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0))
            return 0;
        if (m == WM_KEYDOWN && a->shortcutKey(w, true))
            return 0;
        if (m == WM_CHAR && (w == 6 || (h == a->searchEdit && (w == 1 || w == VK_RETURN || w == VK_ESCAPE))))
            return 0;
        if (m == WM_LBUTTONDOWN || m == WM_POINTERDOWN || m == WM_SETFOCUS) {
            if (a->panel)
                a->closePanel();
            a->stopInertia();
        }
        if (h != a->searchEdit && m == WM_KEYDOWN && (w == VK_RETURN || w == VK_ESCAPE)) {
            a->submitEdit(h, w == VK_RETURN);
            return 0;
        }
        if (m == WM_GETDLGCODE)
            return DLGC_WANTALLKEYS;
        return DefSubclassProc(h, m, w, l);
    }
    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        runtimeHeartbeat(m);
        auto *a = reinterpret_cast<App *>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            a = static_cast<App *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
            a->window = h;
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(a));
            windows.push_back(a);
        }
        if (!a)
            return DefWindowProcW(h, m, w, l);
        if (a->diagnostics.message(m, w, l))
            a->invalidate();
        if (mouseInputMessage(m) && !a->mouseInput(m))
            return 0;
        switch (m) {
        case WM_ENTERSIZEMOVE:
            a->cancelTitlePress();
            a->closePanel();
            a->stopInertia();
            GetWindowRect(h, &a->moveStart);
            a->moveSize = {a->moveStart.right - a->moveStart.left, a->moveStart.bottom - a->moveStart.top};
            a->windowMoving = true;
            a->windowResizing = false;
            a->moveCancelled = false;
            a->dragProbeKnown = false;
            if (!a->smoke)
                // TIMERPROC also runs inside Windows' modal move loop and covers stationary hovering.
                SetTimer(h, windowDragTimer, 32, windowDragTick);
            return 0;
        case WM_SIZING:
            a->windowResizing = true;
            KillTimer(h, windowDragTimer);
            a->clearMergeTarget();
            return TRUE;
        case WM_MOVING: {
            if (!a->windowResizing) {
                POINT screen{};
                GetCursorPos(&screen);
                a->updateMergeTarget(screen);
                auto *box = reinterpret_cast<RECT *>(l);
                if (a->moveSize.cx && a->moveSize.cy) {
                    const double scale = a->mergePreview ? .94 : 1.;
                    box->right = box->left + LONG(a->moveSize.cx * scale);
                    box->bottom = box->top + LONG(a->moveSize.cy * scale);
                }
            }
            return TRUE;
        }
        case WM_EXITSIZEMOVE: {
            POINT screen{};
            GetCursorPos(&screen);
            RECT box{};
            GetWindowRect(h, &box);
            const bool returnedToStart = EqualRect(&box, &a->moveStart) != FALSE;
            a->endWindowMove(screen, a->moveCancelled || GetAsyncKeyState(VK_ESCAPE) < 0 || returnedToStart);
            return 0;
        }
        case WM_NCCALCSIZE:
            if (w) {
                if (IsZoomed(h) && !IsIconic(h) && !a->fullscreen) {
                    MONITORINFO monitor{};
                    monitor.cbSize = sizeof(monitor);
                    const auto proposed = reinterpret_cast<NCCALCSIZE_PARAMS *>(l)->rgrc[0];
                    runtimeEvent(RuntimeThread::Ui, "nccalc.proposed.xy", proposed.left, proposed.top);
                    runtimeEvent(RuntimeThread::Ui, "nccalc.proposed.wh", proposed.right - proposed.left, proposed.bottom - proposed.top);
                    runtimeEvent(RuntimeThread::Ui, "nccalc.current-monitor", reinterpret_cast<INT_PTR>(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST)));
                    runtimeEvent(RuntimeThread::Ui, "nccalc.proposed-monitor", reinterpret_cast<INT_PTR>(MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST)));
                    // During restore USER32 has updated the show state but the
                    // HWND may still have its minimized/previous-screen rectangle.
                    // The new client rect must use the proposed destination.
                    if (GetMonitorInfoW(MonitorFromRect(&proposed, MONITOR_DEFAULTTONEAREST), &monitor))
                        reinterpret_cast<NCCALCSIZE_PARAMS *>(l)->rgrc[0] = monitor.rcWork;
                }
            }
            return 0;
        case WM_NCHITTEST: {
            if (a->fullscreen || a->closePrompt)
                return HTCLIENT;
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &p);
            double x = p.x / a->dpi(), y = p.y / a->dpi(), ww = a->width(), hh = a->height();
            if (!IsZoomed(h)) {
                bool left = x<6, right = x> ww - 6, top = y<6, bottom = y> hh - 6;
                if (top && left)
                    return HTTOPLEFT;
                if (top && right)
                    return HTTOPRIGHT;
                if (bottom && left)
                    return HTBOTTOMLEFT;
                if (bottom && right)
                    return HTBOTTOMRIGHT;
                if (left)
                    return HTLEFT;
                if (right)
                    return HTRIGHT;
                if (bottom)
                    return HTBOTTOM;
                if (top)
                    return HTTOP;
            }
            const auto navigationBox = a->navigation();
            if (y < a->header() && x > a->fileEdge() && x < ww - 138 &&
                (x < navigationBox.left || x > navigationBox.right))
                return HTCAPTION;
            return HTCLIENT;
        }
        case WM_CREATE: {
            const BOOL feedback = FALSE;
            for (const auto kind : {FEEDBACK_PEN_BARRELVISUALIZATION, FEEDBACK_PEN_TAP,
                                    FEEDBACK_PEN_DOUBLETAP, FEEDBACK_PEN_PRESSANDHOLD, FEEDBACK_PEN_RIGHTTAP})
                SetWindowFeedbackSetting(h, kind, 0, sizeof(feedback), &feedback);
            a->fieldBackground = CreateSolidBrush(RGB(244, 246, 250));
            a->pageEdit = CreateWindowExW(
                0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_CENTER | ES_AUTOHSCROLL, 0, 0, 42, 23, h,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(pageId)), a->instance, nullptr);
            a->zoomEdit = CreateWindowExW(
                0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_CENTER | ES_AUTOHSCROLL, 0, 0, 72, 23, h,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(zoomId)), a->instance, nullptr);
            a->searchEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL,
                0, 0, 164, 24, h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(searchId)), a->instance, nullptr);
            SendMessageW(a->searchEdit, EM_SETLIMITTEXT, 256, 0);
            SendMessageW(a->searchEdit, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"在文档中查找"));
            for (HWND edit : {a->pageEdit, a->zoomEdit, a->searchEdit}) {
                SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(a->font), TRUE);
                SetWindowSubclass(edit, editProc, 1, reinterpret_cast<DWORD_PTR>(a));
            }
            DragAcceptFiles(h, TRUE);
            a->tooltips = CreateWindowExW(
                WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, h, nullptr, a->instance, nullptr);
            if (a->tooltips)
                SendMessageW(a->tooltips, TTM_SETMAXTIPWIDTH, 0, 300);
            if (!a->smoke) {
                try {
                    if (!sharedStorage)
                        sharedStorage = std::make_shared<Storage>();
                    a->storage = sharedStorage;
                    a->loadSettings();
                    a->recent = a->storage->readRecent();
                } catch (...) {
                    a->notice = L"无法写入 EXE 旁的 InkHorn-data 文件夹，请检查目录权限并及时保存 PDF。";
                }
                try {
                    if (!sharedMonitor)
                        sharedMonitor = std::make_shared<RuntimeMonitor>(a->diagnosticDirectory());
                    a->runtimeMonitor = sharedMonitor;
                } catch (...) {
                    a->showToast(L"无法创建运行诊断日志，请检查 InkHorn-data 目录权限", true);
                }
            }
            if (!sharedEngine)
              sharedEngine = std::make_shared<PdfEngine>([](std::shared_ptr<Result> r) {
                auto *p = new std::shared_ptr<Result>(std::move(r));
                if (!PostMessageW(broker, resultMessage, 0, reinterpret_cast<LPARAM>(p)))
                    delete p;
            });
            a->engine = sharedEngine;
            SetTimer(h, 1, 150, nullptr);
            return 0;
        }
        case WM_SIZE: {
            RuntimeStage stage(RuntimeThread::Ui, "wm.size");
            traceWindow("WM_SIZE", h, w);
            a->minimized = w == SIZE_MINIMIZED;
            if (a->minimized) {
                a->finishInterruptedInput();
                a->cancelTitlePress();
                a->clearMergeTarget();
                KillTimer(h, windowDragTimer);
                KillTimer(h, 3);
                a->closePanel();
                // Cancel preview work only. PDF saves and recovery writes continue.
                for (auto &s : a->sessions) {
                    a->engine->cancelRender(s.id);
                    a->engine->cancelText(s.id);
                    a->cancelPreview(s);
                    s.reader.linkTicket = 0;
                    s.pending = s.pendingText = -1;
                    s.pendingTicket = 0;
                    s.textTicket = a->nextTextTicket++;
                }
                return 0;
            }
            if (!LOWORD(l) || !HIWORD(l)) return 0;
            if (a->windowMoving && !a->windowResizing) {
                // Temporary attraction feedback does not change fit/zoom or queue PDF renders.
                if (a->target)
                    { RuntimeStage resize(RuntimeThread::Ui, "d2d.hwnd.Resize.preview");
                      const auto hr = a->target->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
                      runtimeEvent(RuntimeThread::Ui, "d2d.Resize.result", hr);
                      if (FAILED(hr)) a->releaseGraphics(); }
                a->invalidate();
                return 0;
            }
            a->stopInertia();
            a->inkBrush.Reset();
            a->inkTarget.Reset();
            a->liveBrush.Reset();
            a->liveTarget.Reset();
            a->inkValid = a->liveValid = false;
            a->inkUnavailable = false;
            if (a->panel)
                a->closePanel();
            if (a->target)
                { RuntimeStage resize(RuntimeThread::Ui, "d2d.hwnd.Resize");
                  const auto hr = a->target->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
                  runtimeEvent(RuntimeThread::Ui, "d2d.Resize.result", hr);
                  if (FAILED(hr)) a->releaseGraphics(); }
            if (a->pageEdit)
                a->layout();
            return 0;
        }
        case WM_SHOWWINDOW:
            traceWindow("WM_SHOWWINDOW", h, w);
            if (!w) {
                a->stopInertia();
                a->finishInterruptedInput();
            } else {
                a->layout();
                a->invalidate();
            }
            break;
        case WM_DISPLAYCHANGE:
            traceWindow("WM_DISPLAYCHANGE", h, w);
            a->releaseGraphics();
            a->layout();
            a->invalidate();
            return 0;
        case WM_DPICHANGED: {
            RuntimeStage stage(RuntimeThread::Ui, "wm.dpiChanged");
            traceWindow("WM_DPICHANGED", h, w);
            a->closePanel();
            a->releaseGraphics();
            auto *r = reinterpret_cast<RECT *>(l);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            a->layout();
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto *info = reinterpret_cast<MINMAXINFO *>(l);
            info->ptMinTrackSize = {LONG(680 * a->dpi()), LONG(420 * a->dpi())};
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(l) == a->pageEdit || reinterpret_cast<HWND>(l) == a->zoomEdit ||
                reinterpret_cast<HWND>(l) == a->searchEdit) {
                auto dc = reinterpret_cast<HDC>(w);
                SetBkColor(dc, RGB(244, 246, 250));
                SetTextColor(dc, RGB(67, 78, 98));
                return reinterpret_cast<LRESULT>(a->fieldBackground);
            }
            break;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                if (a->penPositionKnown && a->penContact.active()) {
                    a->refreshCursor();
                    return TRUE;
                }
                if (reinterpret_cast<HWND>(w) == a->pageEdit || reinterpret_cast<HWND>(w) == a->zoomEdit ||
                    reinterpret_cast<HWND>(w) == a->searchEdit) {
                    if (!a->smoke)
                        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                    return TRUE;
                }
                if (a->penPositionKnown && (a->penNear || a->penContact.active())) {
                    a->refreshCursor();
                    return TRUE;
                }
                POINT p{};
                GetCursorPos(&p);
                ScreenToClient(h, &p);
                a->updateCursorAt(p.x / a->dpi(), p.y / a->dpi());
                return TRUE;
            }
            break;
        case WM_PAINT:
            a->paint();
            a->refreshCursor();
            return 0;
        case WM_TIMER:
            if (w == 4 || w == windowDragTimer) {
                windowDragTick(h, m, w, 0);
                return 0;
            }
            if (w == 3) {
                a->restartSearch();
                return 0;
            }
            if (w == 2) {
                a->animateScroll();
                return 0;
            }
            if (w == 1) {
                if (a->railUntil && inputTime() >= a->railUntil) {
                    a->railUntil = 0;
                    if (!a->presentationPaused()) a->invalidate();
                }
                if (a->gesture == Gesture::Text && a->mouseContact && a->doc() && !a->presentationPaused()) {
                    auto p = a->selectionMouse;
                    auto *s = a->doc();
                    double dy = p.y < a->header() + 22 ? -55 : p.y > a->height() - 22 ? 55 : 0;
                    double dx = p.x < a->paperLeft() ? -40 : p.x > a->paperRight() ? 40 : 0;
                    if (dy || dx) {
                        s->scroll += dy;
                        s->horizontal += dx;
                        a->clampScroll();
                        a->move(p.x, p.y);
                    }
                }
                a->expireToast(inputTime());
                a->requestPage();
                if (a->storage && !a->storage->lastError().empty()) {
                    a->notice = a->storage->lastError();
                    a->invalidate();
                }
            }
            return 0;
        case resultMessage: {
            auto *p = reinterpret_cast<std::shared_ptr<Result> *>(l);
            a->result(std::move(*p));
            delete p;
            return 0;
        }
        case WM_DROPFILES: {
            auto drop = reinterpret_cast<HDROP>(w);
            UINT n = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
            for (UINT i = 0; i < n; ++i) {
                wchar_t path[32768]{};
                DragQueryFileW(drop, i, path, 32768);
                a->open(path);
            }
            DragFinish(drop);
            return 0;
        }
        case WM_LBUTTONDOWN:
            if (a->middlePan) return 0;
            if (a->penContact.active())
                return 0;
            if (!a->smoke) SetFocus(h);
            a->penNear = a->penTemporaryEraser = false;
            if (a->gesture != Gesture::None)
                a->finishGesture();
            {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                if (!a->closePrompt && a->fileAreaContains(screen)) {
                    a->beginTitlePress(screen);
                    return 0;
                }
            }
            a->down(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(), false, .5, false,
                    inputTime(), false, false, (w & (MK_CONTROL | MK_SHIFT)) == MK_CONTROL && GetKeyState(VK_MENU) >= 0);
            a->mouseContact = a->gesture != Gesture::None;
            if (a->mouseContact)
                SetCapture(h);
            if (a->mouseContact)
                a->presentInkIfDue();
            return 0;
        case WM_MOUSEMOVE:
            if (a->titlePressed) {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                if (a->moveTitlePress(screen) && !a->smoke)
                    SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(screen.x, screen.y));
                return 0;
            }
            if (a->penContact.active()) {
                a->refreshCursor();
                return 0;
            }
            a->penTemporaryEraser = false;
            a->updateCursorAt(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
            if (a->closePrompt) {
                const int hit = a->closeButtonHit(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
                if (hit != a->closePromptHover) {
                    a->closePromptHover = hit;
                    a->invalidate();
                }
                return 0;
            }
            if (a->mouseContact && (w & (a->middlePan ? MK_MBUTTON : MK_LBUTTON)) && a->gesture != Gesture::None) {
                a->move(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
                a->presentInkIfDue();
            } else if (!a->mouseContact)
                a->hover(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
            {
                TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, h, 0};
                TrackMouseEvent(&tracking);
            }
            return 0;
        case WM_MOUSELEAVE:
            a->railHover = false;
            a->sidebarHover = -1;
            a->hoverControl = -1;
            a->invalidate();
            return 0;
        case WM_LBUTTONUP:
            a->endDriverPan();
            if (a->middlePan) return 0;
            if (a->titlePressed) {
                POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                ClientToScreen(h, &screen);
                a->endTitlePress(screen);
                return 0;
            }
            if (!a->mouseContact)
                return 0;
            a->releaseAt(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(),
                         (w & (MK_CONTROL | MK_SHIFT)) == MK_CONTROL && GetKeyState(VK_MENU) >= 0);
            a->mouseContact = false;
            a->hover(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
            ReleaseCapture();
            a->presentInkIfDue();
            return 0;
        case WM_MBUTTONDOWN:
            a->middleDown(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi(),
                          a->navigationPenMessage || a->recentPenInput());
            return 0;
        case WM_MBUTTONUP:
            if (a->middlePan) {
                a->releaseAt(GET_X_LPARAM(l) / a->dpi(), GET_Y_LPARAM(l) / a->dpi());
                a->mouseContact = a->middlePan = false;
                if (GetCapture() == h) ReleaseCapture();
                a->refreshCursor();
            }
            return 0;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_POINTERWHEEL:
        case WM_POINTERHWHEEL: {
            POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            ScreenToClient(h, &p);
            const bool mouseWheel = m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL;
            const bool control = (mouseWheel && (GET_KEYSTATE_WPARAM(w) & MK_CONTROL)) || GetKeyState(VK_CONTROL) < 0;
            const bool shift = (mouseWheel && (GET_KEYSTATE_WPARAM(w) & MK_SHIFT)) || GetKeyState(VK_SHIFT) < 0;
            const bool horizontal = m == WM_MOUSEHWHEEL || m == WM_POINTERHWHEEL;
            POINTER_INPUT_TYPE type{};
            const bool knownPointer = !mouseWheel && GetPointerType(GET_POINTERID_WPARAM(w), &type);
            const bool explicitOtherDevice = (mouseWheel && a->navigationTouchpadMessage) || (knownPointer && type != PT_PEN);
            const bool precise = !explicitOtherDevice && ((knownPointer && type == PT_PEN) ||
                                 (mouseWheel && a->navigationPenMessage) || a->driverPanActive || a->recentPenInput());
            const auto action = wheelAction(horizontal, control, GetKeyState(VK_MENU) < 0, shift);
            a->diagnostics.navigation(precise,
                                      action == WheelAction::Zoom ? "zoom" : action == WheelAction::Horizontal ? "horizontal" : "vertical");
            a->scroll(GET_WHEEL_DELTA_WPARAM(w) / 120.0, p.x / a->dpi(), p.y / a->dpi(), inputTime(),
                      horizontal, control, GetKeyState(VK_MENU) < 0, shift, precise);
            return 0;
        }
        case WM_HSCROLL:
        case WM_VSCROLL:
            if (a->legacyScroll(m == WM_HSCROLL, w, l)) return 0;
            break;
        case WM_GESTURE: {
            GESTUREINFO info{sizeof(info)};
            if (GetGestureInfo(reinterpret_cast<HGESTUREINFO>(l), &info)) {
                if (a->zoomGesture(info)) {
                    CloseGestureInfoHandle(reinterpret_cast<HGESTUREINFO>(l));
                    return 0;
                }
                if (info.dwID == GID_END) a->pinchDistance = 0;
            }
            break; // DefWindowProc owns unhandled handles, including GID_BEGIN / GID_END.
        }
        case WM_POINTERENTER:
        case WM_POINTERLEAVE: {
            POINTER_INPUT_TYPE type{};
            if (GetPointerType(GET_POINTERID_WPARAM(w), &type) && type == PT_PEN) {
                POINTER_PEN_INFO info{};
                if (GetPointerPenInfo(GET_POINTERID_WPARAM(w), &info)) {
                    if (a->diagnostics.pen(m, info))
                        a->invalidate();
                    a->penInput(m, info);
                }
            }
            return 0;
        }
        case WM_POINTERDOWN:
        case WM_POINTERUPDATE:
        case WM_POINTERUP: {
            UINT id = GET_POINTERID_WPARAM(w);
            POINTER_INPUT_TYPE type{};
            if (!GetPointerType(id, &type))
                break;
            if (type == PT_PEN) {
                POINTER_PEN_INFO info{};
                if (!GetPointerPenInfo(id, &info))
                    return 0;
                if (a->diagnostics.pen(m, info))
                    a->invalidate();
                std::vector<POINTER_PEN_INFO> history;
                // Fetch history before focus/popup operations can retrieve another window message.
                if (m == WM_POINTERUPDATE && a->penContact.owns(id) && a->gesture != Gesture::Pan &&
                    a->gesture != Gesture::Toolbar) {
                    UINT32 count = 0;
                    GetPointerPenInfoHistory(id, &count, nullptr);
                    count = std::min<UINT32>(count, 2048);
                    history.resize(count);
                    if (count && GetPointerPenInfoHistory(id, &count, history.data())) {
                        history.resize(std::min<size_t>(count, history.size()));
                    } else
                        history.clear();
                }
                a->penInput(m, info, history);
                return 0;
            }
            if (type == PT_TOUCH && !a->penNear) {
                POINTER_INFO info{};
                if (GetPointerInfo(id, &info)) {
                    auto p = info.ptPixelLocation;
                    ScreenToClient(h, &p);
                    if (m == WM_POINTERDOWN) {
                        if (a->activePointer)
                            return 0;
                        a->activePointer = id;
                        a->stopInertia();
                        if (a->panel) {
                            a->closePanel();
                        }
                        if (!a->doc() || a->closePrompt || p.y / a->dpi() < a->header() ||
                            p.x / a->dpi() < a->sidebarWidth() || a->rail().contains(p.x / a->dpi(), p.y / a->dpi()) ||
                            a->toolbarContains(p.x / a->dpi(), p.y / a->dpi()))
                            a->down(p.x / a->dpi(), p.y / a->dpi());
                        else
                            a->beginPan(p.x / a->dpi(), p.y / a->dpi(), false,
                                        a->pageAt(p.x / a->dpi(), p.y / a->dpi()) < 0);
                    } else if (a->activePointer != id)
                        return 0;
                    else if (m == WM_POINTERUP) {
                        a->releaseAt(p.x / a->dpi(), p.y / a->dpi());
                        a->activePointer = 0;
                    } else if (a->gesture == Gesture::Pan || a->gesture == Gesture::Toolbar ||
                               a->gesture == Gesture::Sidebar || a->gesture == Gesture::Rail)
                        a->move(p.x / a->dpi(), p.y / a->dpi());
                }
                return 0;
            }
            break;
        }
        case WM_POINTERCAPTURECHANGED:
            // Windows also sends this after a normal pen-up. Do not cancel its new inertia.
            if (a->gesture != Gesture::None)
                a->finishInterruptedInput();
            a->activePointer = 0;
            return 0;
        case WM_CAPTURECHANGED:
            a->titlePressed = false;
            if (a->mouseContact)
                a->finishInterruptedInput();
            return 0;
        case WM_CANCELMODE:
            a->moveCancelled = true;
            a->pinchDistance = 0;
            KillTimer(h, windowDragTimer);
            a->cancelTitlePress();
            a->clearMergeTarget();
            a->finishInterruptedInput();
            a->activePointer = 0;
            return 0;
        case WM_ACTIVATEAPP:
            traceWindow("WM_ACTIVATEAPP", h, w);
            if (!w) {
                a->pinchDistance = 0;
                a->spacePanHeld = a->altWheelZoomed = false;
                a->moveCancelled = true;
                KillTimer(h, windowDragTimer);
                a->cancelTitlePress();
                a->clearMergeTarget();
                a->penNear = a->penTemporaryEraser = false;
                a->closePanel();
                a->finishInterruptedInput();
            }
            return 0;
        case WM_ACTIVATE:
            traceWindow("WM_ACTIVATE", h, w);
            if (LOWORD(w) != WA_INACTIVE)
                lastActive = a;
            else
                a->spacePanHeld = false;
            break;
        case WM_KILLFOCUS:
            a->finishInterruptedInput();
            break;
        case WM_KEYUP:
            if (w == VK_SPACE) { a->holdPan(false); return 0; }
            break;
        case WM_SYSKEYUP:
            if (w == VK_MENU && a->altWheelZoomed) { a->altWheelZoomed = false; return 0; }
            break;
        case WM_COMMAND:
            if (LOWORD(w) == searchId && HIWORD(w) == EN_CHANGE && a->searchVisible) {
                // Invalidate the old query immediately; debounce the new scan.
                if (auto *s = a->doc()) {
                    a->engine->cancelText(s->id);
                    s->textTicket = a->nextTextTicket++;
                    s->pendingText = -1;
                    s->query.clear();
                    s->matches.clear();
                    s->searchIndex = -1;
                }
                SetTimer(h, 3, 180, nullptr);
                a->invalidate();
                return 0;
            }
            break;
        case WM_XBUTTONUP:
            if (!a->closePrompt && !a->panel)
                a->historyJump(GET_XBUTTON_WPARAM(w) == XBUTTON2);
            return TRUE;
        case WM_SYSKEYDOWN:
            if ((w == VK_LEFT || w == VK_RIGHT) && (l & (1LL << 29)) && !a->panel && !a->closePrompt &&
                GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_SHIFT) >= 0) {
                a->historyJump(w == VK_RIGHT);
                return 0;
            }
            if (w != VK_F10 || GetKeyState(VK_MENU) < 0) break;
            [[fallthrough]];
        case WM_KEYDOWN: {
            if (w == VK_ESCAPE && a->titlePressed) {
                a->cancelTitlePress();
                return 0;
            }
            if (a->closePrompt) {
                if (w == VK_ESCAPE)
                    a->answerClosePrompt(0);
                else if (w == VK_RETURN || w == VK_SPACE)
                    a->answerClosePrompt(a->closePromptFocus);
                else if (w == VK_TAB || w == VK_LEFT || w == VK_RIGHT) {
                    const int direction = w == VK_LEFT || (w == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? -1 : 1;
                    a->closePromptFocus = (a->closePromptFocus + 3 + direction) % 3;
                    a->invalidate();
                }
                return 0;
            }
            if (a->popupKey(w))
                return 0;
            if (w == VK_SPACE && GetKeyState(VK_CONTROL) >= 0 && GetKeyState(VK_MENU) >= 0) {
                a->holdPan(true);
                return 0;
            }
            if (a->shortcutKey(w))
                return 0;
            if (w == VK_ESCAPE) {
                if (a->doc()) a->doc()->reader.linkTicket = 0;
                a->stopInertia();
                if (a->searchVisible)
                    a->closeSearch();
                else if (a->panel)
                    a->closePanel();
                else if (a->gesture != Gesture::None)
                    a->cancelGesture();
                else if (auto *s = a->doc(); s && s->selectionPage >= 0) {
                    s->selectionPage = -1;
                    a->invalidate();
                }
                else if (a->fullscreen)
                    a->toggleFullscreen();
                return 0;
            }
            if (w == VK_F3 && a->searchVisible) {
                a->navigateSearch(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
                return 0;
            }
            return 0;
        }
        case WM_CLOSE:
            a->closeWindow();
            return 0;
        case WM_CHAR:
            if (a->panel && a->panelKind == PanelKind::Color && a->hexFocused) {
                const wchar_t character = wchar_t(w);
                if ((character >= L'0' && character <= L'9') || (character >= L'a' && character <= L'f') ||
                    (character >= L'A' && character <= L'F') || character == L'#') {
                    if (a->hexSelected)
                        a->draftHex.clear();
                    a->hexSelected = false;
                    if (a->draftHex.size() < 7)
                        a->draftHex.push_back(character);
                    Color parsed;
                    if (parseColorHex(a->draftHex, parsed))
                        a->draftColor = colorHsv(parsed);
                    InvalidateRect(a->panel, nullptr, FALSE);
                }
                return 0;
            }
            break;
        case WM_DESTROY: {
            RuntimeStage stage(RuntimeThread::Ui, "ui.shutdown");
            a->clearMergeTarget();
            KillTimer(h, windowDragTimer);
            a->cancelTitlePress();
            for (auto *other : windows)
                if (other != a && other->mergeTarget == h)
                    other->clearMergeTarget();
                else if (other != a && other->mergeSource == h)
                    other->closePanel();
            a->diagnostics.stop();
            KillTimer(h, 1);
            a->stopInertia();
            a->closePanel();
            a->persistSettings();
            a->engine.reset();
            a->storage.reset();
            a->runtimeMonitor.reset();
            std::erase(windows, a);
            if (lastActive == a)
                lastActive = windows.empty() ? nullptr : windows.front();
            if (windows.empty()) {
                sharedEngine.reset();
                sharedStorage.reset();
                sharedMonitor.reset();
            }
            {
                MSG pending{};
                while (PeekMessageW(&pending, h, resultMessage, resultMessage, PM_REMOVE))
                    delete reinterpret_cast<std::shared_ptr<Result> *>(pending.lParam);
            }
            if (a->font)
                DeleteObject(a->font);
            if (a->fieldBackground)
                DeleteObject(a->fieldBackground);
            if (windows.empty())
                PostQuitMessage(0);
            return 0;
        }
        case WM_NCDESTROY:
            std::erase(windows, a);
            a->window = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            PostMessageW(broker, cleanupWindowsMessage, 0, 0);
            break;
        }
        return DefWindowProcW(h, m, w, l);
    }
};
#ifdef INKHORN_READER_TEST
#include "../tests/reader_smoke.hpp"
#endif
int run(HINSTANCE instance, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argumentCount{};
    auto arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    std::vector<std::wstring> startupArguments;
    for (int i = 1; arguments && i < argumentCount; ++i)
        startupArguments.emplace_back(arguments[i]);
    if (arguments)
        LocalFree(arguments);
    const auto hasFlag = [&](const wchar_t *flag) {
        return std::find(startupArguments.begin(), startupArguments.end(), flag) != startupArguments.end();
    };
    const bool testMode = hasFlag(L"--smoke-test") || hasFlag(L"--performance-test") ||
        hasFlag(L"--profile-scroll") || hasFlag(L"--ink-quality-test") || hasFlag(L"--short-stroke-test") ||
        hasFlag(L"--settings-test") || hasFlag(L"--navigation-test") || hasFlag(L"--display-lifecycle-test") ||
        hasFlag(L"--display-pdf-test") || hasFlag(L"--window-lifecycle-test") || hasFlag(L"--reader-test");
    wchar_t executable[32768]{};
    GetModuleFileNameW(nullptr, executable, DWORD(std::size(executable)));
    std::wstring brokerName = instanceKey(executable);
    std::optional<InstanceLock> instanceLock;
    if (testMode)
        brokerName += L"-test-" + std::to_wstring(GetCurrentProcessId());
    else {
        instanceLock.emplace(brokerName);
        if (!instanceLock->valid()) {
            MessageBoxW(nullptr, L"无法初始化窗口会话。", L"InkHorn", MB_OK | MB_ICONERROR);
            return 8;
        }
        if (!instanceLock->primary()) {
            int count{};
            auto args = CommandLineToArgvW(GetCommandLineW(), &count);
            std::vector<std::filesystem::path> paths;
            for (int i = 1; args && i < count; ++i)
                paths.emplace_back(std::filesystem::absolute(args[i]));
            if (args)
                LocalFree(args);
            const auto deadline = GetTickCount64() + 5000;
            while (GetTickCount64() < deadline) {
                if (auto receiver = FindWindowExW(HWND_MESSAGE, nullptr, brokerClass, brokerName.c_str())) {
                    if (forwardOpen(receiver, paths))
                        return 0;
                    break;
                }
                if (instanceLock->recover())
                    break;
                Sleep(20);
            }
            if (!instanceLock->primary()) {
                MessageBoxW(nullptr, L"现有 InkHorn 窗口暂时无法接收文件，请等待当前操作完成后重试。",
                            L"InkHorn", MB_OK | MB_ICONINFORMATION);
                return 8;
            }
        }
    }
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    struct ComLifetime {
        bool initialized{};
        ~ComLifetime() { if (initialized) CoUninitialize(); }
    } comLifetime{SUCCEEDED(com)};
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    App a;
    a.instance = instance;
    const bool performance = hasFlag(L"--performance-test");
    const bool profile = hasFlag(L"--profile-scroll");
    const bool quality = hasFlag(L"--ink-quality-test");
    const bool shortStrokes = hasFlag(L"--short-stroke-test");
    a.smoke = testMode;
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, a.factory.GetAddressOf())) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown **>(a.textFactory.GetAddressOf())))) {
        MessageBoxW(nullptr, L"无法初始化 Windows 图形组件。", L"InkHorn", MB_OK | MB_ICONERROR);
        return 1;
    }
    a.textFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 14, L"zh-CN",
                                    &a.format);
    a.textFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12, L"zh-CN",
                                    &a.smallFormat);
    a.textFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 20, L"zh-CN",
                                    &a.homeTitle);
    for (auto *textFormat : {a.format.Get(), a.smallFormat.Get()}) {
        if (!textFormat)
            continue;
        textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(a.textFactory->CreateEllipsisTrimmingSign(textFormat, &ellipsis)))
            textFormat->SetTrimming(&trimming, ellipsis.Get());
    }
    auto style = D2D1::StrokeStyleProperties();
    style.startCap = style.endCap = style.dashCap = D2D1_CAP_STYLE_ROUND;
    style.lineJoin = D2D1_LINE_JOIN_ROUND;
    a.factory->CreateStrokeStyle(style, nullptr, 0, &a.roundStyle);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = App::proc;
    wc.hInstance = instance;
    wc.hCursor = nullptr; // All client cursors are explicitly selected; no class-arrow reset mid-pen input.
    wc.lpszClassName = L"InkHornWindow";
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(100));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(100), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                               LR_SHARED));
    if (!wc.hIcon)
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);
    wc.lpfnWndProc = App::panelProc;
    wc.lpszClassName = L"InkHornPanel";
    wc.hIcon = nullptr;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = App::brokerProc;
    wc.lpszClassName = brokerClass;
    RegisterClassExW(&wc);
    App::broker = CreateWindowExW(0, brokerClass, brokerName.c_str(), 0, 0, 0, 0, 0,
                                   HWND_MESSAGE, nullptr, instance, nullptr);
    if (!App::broker)
        return 2;
    struct BrokerLifetime {
        ~BrokerLifetime() {
            App::sharedEngine.reset();
            MSG pending{};
            while (PeekMessageW(&pending, App::broker, 0, 0, PM_REMOVE)) {
                if (pending.message == resultMessage)
                    delete reinterpret_cast<std::shared_ptr<Result> *>(pending.lParam);
                else if (pending.message == openDocumentsMessage)
                    delete reinterpret_cast<std::vector<std::filesystem::path> *>(pending.lParam);
            }
            App::detached.clear();
            App::deferredOpens.clear();
            App::pendingOpenRequests = 0;
            DestroyWindow(App::broker);
            App::broker = nullptr;
        }
    } brokerLifetime;
    auto h = CreateWindowExW(0, L"InkHornWindow", L"InkHorn", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1160, 860, nullptr, nullptr, instance, &a);
    if (!h)
        return 2;
    MARGINS margins{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(h, &margins);
    SetWindowPos(h, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ShowWindow(h, a.smoke ? SW_HIDE : show);
    UpdateWindow(h);
    a.layout();
#ifdef INKHORN_READER_TEST
    if (hasFlag(L"--reader-test")) {
        const bool ok = readerSmoke(a);
        DestroyWindow(h);
        return ok ? 0 : 13;
    }
#endif
    if (hasFlag(L"--window-lifecycle-test")) {
        const bool ok = a.windowLifecycleCheck();
        DestroyWindow(h);
        return ok ? 0 : 12;
    }
    if (hasFlag(L"--display-lifecycle-test") || hasFlag(L"--display-pdf-test")) {
        a.runtimeMonitor = std::make_shared<RuntimeMonitor>(std::filesystem::current_path() / "display-diagnostics");
        const bool ok = a.displayLifecycleCheck(hasFlag(L"--display-pdf-test"));
        DestroyWindow(h);
        return ok ? 0 : 11;
    }
    if (hasFlag(L"--navigation-test")) {
        a.paint();
        const bool ok = a.navigationCheck();
        DestroyWindow(h);
        return ok ? 0 : 10;
    }
    if (hasFlag(L"--settings-test")) {
        a.paint();
        const bool ok = a.settingsCheck();
        DestroyWindow(h);
        return ok ? 0 : 9;
    }
    if (shortStrokes) {
        const bool ok = a.shortStrokeCheck();
        DestroyWindow(h);
        return ok ? 0 : 7;
    }
    if (quality) {
        const bool ok = a.inkQualityCheck();
        DestroyWindow(h);
        return ok ? 0 : 6;
    }
    if (profile) {
        int count{};
        auto args = CommandLineToArgvW(GetCommandLineW(), &count);
        bool ok = false;
        for (int i = 1; args && i + 1 < count; ++i)
            if (std::wstring_view(args[i]) == L"--profile-scroll")
                ok = a.profileScroll(args[i + 1], i + 2 < count ? _wtof(args[i + 2]) : 1);
        if (args)
            LocalFree(args);
        DestroyWindow(h);
        return ok ? 0 : 5;
    }
    if (performance) {
        const bool ok = a.performanceCheck();
        DestroyWindow(h);
        return ok ? 0 : 4;
    }
    if (a.smoke) {
        std::ofstream smokeReport("native-ui-smoke-results.txt");
        a.paint();
        const auto emptyButton = a.homeOpenButton();
        bool homeOk = a.tool == 0 && emptyButton.right < a.homeRight().left &&
                      std::abs((a.homeCard().left + a.homeCard().right) / 2 - a.width() / 2) < .01 &&
                      a.homeHit((emptyButton.left + emptyButton.right) / 2, emptyButton.top + 20) == 30;
        a.recent = {L"F:/测试资料/最近阅读.pdf", L"F:/测试资料/第二份文件.pdf"};
        a.paint();
        homeOk = homeOk && a.homeRecentCount() == 2 && a.homeRecentRow(0).left > emptyButton.right;
        a.recent = {std::filesystem::current_path() /
                    ("missing-recent-" + std::to_string(GetCurrentProcessId()) + ".pdf")};
        a.openRecent(0);
        homeOk = homeOk && a.recent.empty() && a.sessions.empty() && !a.toast.empty();
        a.paint();
        a.expireToast(a.toastUntil + 1);
        homeOk = homeOk && a.toast.empty();
        Session missing;
        missing.id = 998;
        missing.path = std::filesystem::current_path() /
                       ("missing-raced-recent-" + std::to_string(GetCurrentProcessId()) + ".pdf");
        missing.fromRecent = true;
        a.recent = {missing.path};
        a.sessions.push_back(std::move(missing));
        a.active = 0;
        auto failedOpen = std::make_shared<Result>();
        failedOpen->document = 998;
        a.result(failedOpen);
        homeOk = homeOk && a.sessions.empty() && a.recent.empty();
        a.expireToast(a.toastUntil + 1);
        a.recent.clear();
        Session demo;
        demo.id = 999;
        demo.path = L"界面测试.pdf";
        demo.pages = {{595, 842}, {595, 842}};
        demo.loading = false;
        demo.history.reset({});
        a.sessions.push_back(std::move(demo));
        a.active = 0;
        a.layout();
        const double x = a.pageLeft(0) + 100, y = a.header() + 80;
        const double beforeWheel = a.doc()->scroll;
        a.scroll(-1, x, y, 1);
        homeOk = homeOk && a.wheel.active() && a.doc()->scroll == beforeWheel;
        a.animateScroll(1.016);
        homeOk = homeOk && a.doc()->scroll > beforeWheel && a.doc()->scroll < beforeWheel + 90;
        for (int i = 2; i <= 20; ++i)
            a.animateScroll(1 + i * .016);
        homeOk = homeOk && !a.wheel.active() && std::abs(a.doc()->scroll - beforeWheel - 90) < .01;
        a.scroll(-1, x, y, 2);
        a.beginPan(4, y);
        homeOk = homeOk && !a.wheel.active() && !a.momentum.active();
        a.finishGesture();
        a.doc()->scroll = 0;
        a.scroll(1, x, y, 3);
        a.animateScroll(3.016);
        homeOk = homeOk && a.doc()->scroll == 0 && !a.wheel.active() && !a.momentum.active();
        a.updateFields();
        a.tool = 1;
        // Keep synthetic timestamps independent of popup/cursor creation cost.
        // Otherwise a deliberately old history sample can become newer than DOWN.
        const DWORD sampleEpoch = GetTickCount() - 2000;
        auto penSample = [&](DWORD time, double xx, double yy, bool contact, UINT flags = 0) {
            POINTER_PEN_INFO p{};
            p.pointerInfo.pointerId = 77;
            p.pointerInfo.pointerType = PT_PEN;
            p.pointerInfo.dwTime = sampleEpoch + time;
            p.pointerInfo.pointerFlags = POINTER_FLAG_INRANGE | (contact ? POINTER_FLAG_INCONTACT : 0);
            p.pointerInfo.hwndTarget = h;
            p.pointerInfo.ptPixelLocation = {LONG(std::round(xx * a.dpi())), LONG(std::round(yy * a.dpi()))};
            ClientToScreen(h, &p.pointerInfo.ptPixelLocation);
            p.penMask = PEN_MASK_PRESSURE;
            p.pressure = contact ? 512 : 0;
            p.penFlags = flags;
            return p;
        };
        // Exercise source changes through native event dispatch, including
        // hover, promoted mouse events, stale system moves, and explicit tools.
        a.tool = 0;
        a.inputToolMode = {};
        const auto routingHistory = a.doc()->history.current().size();
        a.penInput(WM_POINTERENTER, penSample(1, x, y, false));
        homeOk = homeOk && a.tool == 1 && a.gesture == App::Gesture::None;
        SendMessageW(h, WM_MOUSEMOVE, 0, MAKELPARAM(int(x * a.dpi()), int(y * a.dpi())));
        homeOk = homeOk && a.tool == 1; // SendMessage has no physical mouse source.
        const auto oldExtra = SetMessageExtraInfo(0xff515710);
        const bool promotedAccepted = a.mouseInput(WM_LBUTTONDOWN);
        SetMessageExtraInfo(oldExtra);
        homeOk = homeOk && !promotedAccepted && a.tool == 1;
        homeOk = a.mouseInput(WM_LBUTTONDOWN) && homeOk && a.tool == 0;
        for (int chosen = 1; chosen <= 5; ++chosen) {
            const auto bar = a.toolbar();
            const LPARAM click = MAKELPARAM(int((bar.left + 30) * a.dpi()),
                int((bar.top + a.toolsTop() + chosen * 46 + 20) * a.dpi()));
            SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, click);
            SendMessageW(h, WM_LBUTTONUP, 0, click);
            homeOk = homeOk && a.tool == chosen;
            a.penInput(WM_POINTERENTER, penSample(2, x, y, false));
            a.penInput(WM_POINTERUPDATE, penSample(3, x + 2, y, false));
            homeOk = homeOk && a.tool == chosen && a.gesture == App::Gesture::None;
            homeOk = a.mouseInput(WM_LBUTTONDOWN) && homeOk && a.tool == 0;
        }
        const double transitionsStarted = inputTime();
        for (int i = 0; i < 10000; ++i) {
            a.usePenInput();
            if (!a.mouseInput(WM_LBUTTONDOWN))
                homeOk = false;
        }
        const double transitionPairUs = (inputTime() - transitionsStarted) * 100;
        const auto repeatedHover = penSample(4, x, y, false);
        a.penInput(WM_POINTERUPDATE, repeatedHover);
        ValidateRect(h, nullptr);
        const double hoverStarted = inputTime();
        for (int i = 0; i < 10000; ++i)
            a.penInput(WM_POINTERUPDATE, repeatedHover);
        const double hoverUs = (inputTime() - hoverStarted) * 100;
        const bool idleHover = !GetUpdateRect(h, nullptr, FALSE) && a.tool == 1 &&
                              a.doc()->history.current().size() == routingHistory;
        homeOk = homeOk && idleHover;
        std::ofstream routingReport("tool-source-results.json");
        routingReport << "{\n  \"passed\": " << (homeOk ? "true" : "false")
                      << ",\n  \"transition_pairs\": 10000,\n  \"transition_pair_avg_us\": " << transitionPairUs
                      << ",\n  \"hover_messages\": 10000,\n  \"hover_message_avg_us\": " << hoverUs
                      << ",\n  \"repeated_hover_does_not_invalidate\": " << (idleHover ? "true" : "false") << "\n}\n";
        a.inputToolMode = {};
        a.penNear = a.penPositionKnown = false;
        a.tool = 1;
        a.updateFields();
        const auto fieldsBefore = a.fieldTextWrites;
        for (int i = 0; i < 20; ++i)
            a.updateFields();
        const auto penBar = a.toolbar();
        const double uiX = (penBar.left + penBar.right) / 2, uiY = penBar.top + a.toolsTop() + 46 + 20;
        a.penInput(WM_POINTERDOWN, penSample(10, uiX, uiY, true));
        a.penInput(WM_POINTERUP, penSample(20, uiX, uiY, false));
        homeOk = homeOk && a.panel && !a.penContact.active();
        homeOk = homeOk && a.cursorTool(x, y) == 1;
        a.penInput(WM_POINTERUPDATE, penSample(30, x, y, false));
        auto lightContact = penSample(100, x, y, true);
        lightContact.pressure = 1;
        a.penInput(WM_POINTERDOWN, lightContact);
        homeOk = homeOk && !a.workingStroke.points.empty() &&
                 a.workingStroke.points.front().width >= .35 * a.widths[1];
        homeOk = homeOk && !a.panel && a.gesture == App::Gesture::Draw && a.penContact.active();
        const auto currentSample = penSample(110, x + 10, y + 4, true);
        const POINTER_PEN_INFO oldUiHistory[] = {currentSample, penSample(90, uiX, uiY, true),
                                                 penSample(80, uiX, uiY, false)};
        a.penInput(WM_POINTERUPDATE, currentSample, oldUiHistory);
        // Unmarked mouse moves/UP must not affect a currently owned pen stroke.
        SendMessageW(h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(int(uiX * a.dpi()), int(uiY * a.dpi())));
        SendMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(int(uiX * a.dpi()), int(uiY * a.dpi())));
        homeOk = homeOk && a.penContact.active() && a.gesture == App::Gesture::Draw;
        a.penInput(WM_POINTERUP, penSample(120, x + 10, y + 4, false));
        homeOk = homeOk && a.doc()->history.current().size() == 1 && !a.penContact.active();
        if (!a.doc()->history.current().empty()) {
            const auto b = bounds(a.doc()->history.current().front());
            homeOk = homeOk && b.r - b.l < 40;
        }
        a.penInput(WM_POINTERUPDATE, penSample(130, x + 300, y + 150, false));
        homeOk = homeOk && a.doc()->history.current().size() == 1 && a.gesture == App::Gesture::None;
        a.penInput(WM_POINTERDOWN, penSample(200, x, y + 35, true));
        a.penInput(WM_POINTERUPDATE, penSample(210, x + 10, y + 39, true));
        a.penInput(WM_POINTERUPDATE,
                   penSample(220, x + 10, y + 39, true, PEN_FLAG_ERASER | PEN_FLAG_INVERTED));
        homeOk = homeOk && a.gesture == App::Gesture::Erase && a.tool == 1;
        a.penInput(WM_POINTERUP, penSample(230, x + 10, y + 39, false, PEN_FLAG_INVERTED));
        const auto beforeEraser = a.doc()->history.current().size();
        a.penInput(WM_POINTERDOWN, penSample(250, x, y, true, PEN_FLAG_ERASER | PEN_FLAG_INVERTED));
        homeOk = homeOk && a.gesture == App::Gesture::Erase && a.tool == 1;
        a.penInput(WM_POINTERUP, penSample(260, x, y, false, PEN_FLAG_INVERTED));
        homeOk = homeOk && a.doc()->history.current().size() < beforeEraser;
        a.updateFields();
        homeOk = homeOk && a.fieldTextWrites == fieldsBefore;
        a.penContact.end();
        a.activePointer = 0;
        a.penNear = a.penTemporaryEraser = a.penPositionKnown = false;
        a.inputToolMode = {};
        a.doc()->history.reset({});
        a.shapes.clear();
        a.inkValid = false;
        // A pressure change at a stationary nib must still become visible.
        a.down(x, y, false, .02, true, 10);
        const double initialNib = a.workingStroke.points.front().width;
        a.move(x, y, .9, true, 10.02);
        homeOk = homeOk && a.workingStroke.points.size() == 2 &&
                 a.workingStroke.points.back().width > initialNib;
        a.paint();
        const auto stationaryBounds = bounds(a.workingStroke);
        homeOk = homeOk && std::abs(a.liveBounds.l - stationaryBounds.l) < 1e-8 &&
                 std::abs(a.liveBounds.r - stationaryBounds.r) < 1e-8;
        a.finishGesture();
        a.doc()->history.reset({});
        a.shapes.clear();
        a.inkValid = false;
        std::vector<Stroke> erasedRows;
        for (int row = 0; row < 5; ++row)
            erasedRows.push_back({++a.nextStroke, 0, Kind::Ink, {21, 101, 192, 255}, 1.5,
                                  {{60, 100 + row * 20.0, 1.5}, {220, 100 + row * 20.0, 1.5}}});
        a.doc()->history.reset(std::move(erasedRows));
        a.tool = 3;
        const double eraseX = a.pageLeft(0) + 120 * a.doc()->scale;
        const double eraseTop = a.header() + a.topOf(0) - a.doc()->scroll;
        a.down(eraseX, eraseTop + 220 * a.doc()->scale);
        a.move(eraseX, eraseTop + 70 * a.doc()->scale); // Only two mouse samples cross all five rows.
        a.finishGesture();
        homeOk = homeOk && a.doc()->history.current().empty();
        a.undo(false);
        homeOk = homeOk && a.doc()->history.current().size() == 5;
        a.doc()->history.reset({});
        a.shapes.clear();
        a.inkValid = false;
        a.doc()->pending = 1;
        a.doc()->pendingTicket = 42;
        auto staleRender = std::make_shared<Result>();
        staleRender->document = a.doc()->id;
        staleRender->type = Result::Type::Rendered;
        staleRender->renderTicket = 41;
        a.result(staleRender);
        homeOk = homeOk && a.doc()->pending == 1 && a.doc()->pendingTicket == 42 && a.doc()->cache.empty();
        a.doc()->pending = -1;
        a.doc()->pendingTicket = 0;
        a.tool = 1;
        homeOk = homeOk && a.cursorTool(x, y) == 1 && a.cursorTool(4, y) == -1;
        a.tool = 3;
        homeOk = homeOk && a.cursorTool(x, y) == 3 && a.cursorDiameter(3) == a.widths[3];
        a.openPanel();
        homeOk = homeOk && !a.panel && !App::configurableTool(3) && a.cursorDiameter(3) == 4;
        const auto range = a.rangeCursor.get(20, 2, a.colors[1]);
        ICONINFO rangeInfo{};
        homeOk = homeOk && range && GetIconInfo(range, &rangeInfo) && !rangeInfo.fIcon;
        if (rangeInfo.hbmColor) {
            BITMAP bitmap{};
            GetObjectW(rangeInfo.hbmColor, sizeof(bitmap), &bitmap);
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = bitmap.bmWidth;
            info.bmiHeader.biHeight = -bitmap.bmHeight;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            std::vector<uint32_t> pixels(size_t(bitmap.bmWidth) * bitmap.bmHeight);
            HDC dc = CreateCompatibleDC(nullptr);
            homeOk = homeOk && GetDIBits(dc, rangeInfo.hbmColor, 0, bitmap.bmHeight, pixels.data(), &info,
                                         DIB_RGB_COLORS);
            if (dc)
                DeleteDC(dc);
            const auto center = pixels[size_t(rangeInfo.yHotspot) * bitmap.bmWidth + rangeInfo.xHotspot];
            const auto nearCenter =
                pixels[size_t(rangeInfo.yHotspot) * bitmap.bmWidth + rangeInfo.xHotspot + 8];
            homeOk =
                homeOk && (center >> 24) >= 100 && (center >> 24) <= 104 &&
                (nearCenter >> 24) == (center >> 24);
        }
        if (rangeInfo.hbmColor)
            DeleteObject(rangeInfo.hbmColor);
        if (rangeInfo.hbmMask)
            DeleteObject(rangeInfo.hbmMask);
        const auto eraserCursor = a.rangeCursor.eraser(2, a.factory.Get(), a.icons);
        ICONINFO eraserInfo{};
        homeOk = homeOk && eraserCursor && GetIconInfo(eraserCursor, &eraserInfo) &&
                 eraserInfo.xHotspot == 8 && eraserInfo.yHotspot == 8;
        if (eraserInfo.hbmColor)
            DeleteObject(eraserInfo.hbmColor);
        if (eraserInfo.hbmMask)
            DeleteObject(eraserInfo.hbmMask);
        a.leftHand = true;
        const auto mirroredBar = a.toolbar();
        const auto mirrored =
            a.toolbarIconTransform().TransformPoint(D2D1::Point2F(mirroredBar.left + 6, mirroredBar.top));
        homeOk = homeOk && std::abs(mirrored.x - (mirroredBar.right - 6)) < .01;
        a.paint();
        a.leftHand = false;
        a.tool = 1;
        a.down(x, y, false, .2, true);
        a.move(x + 40, y + 20, .8, true);
        a.finishGesture();
        bool ok = homeOk && a.doc()->history.current().size() == 1 && a.graphics();
        const bool settingsOk = a.settingsCheck();
        smokeReport << "settings: " << settingsOk << '\n';
        ok = ok && settingsOk;
        a.functionsMenu();
        ok = ok && a.panelKind == App::PanelKind::Functions &&
             std::none_of(a.menuRows.begin(), a.menuRows.end(),
                          [](const auto &row) { return row.command >= 1000; });
        a.paintPanel();
        a.closePanel();
        a.fileMenu();
        ok = ok && a.panelKind == App::PanelKind::Files && a.menuRows.size() == 2 &&
             a.menuRows[1].command == 1000;
        a.paintPanel();
        a.menuFocus = 1;
        a.popupKey(VK_RETURN);
        ok = ok && !a.panel && a.active == 0;
        a.tool = 1;
        a.chooseColor(7);
        ok = ok && a.panelKind == App::PanelKind::Color;
        a.paintPanel();
        a.draftHex = L"#12ABEF";
        a.hexFocused = true;
        a.commitCustomColor();
        ok = ok && a.palette[7].r == 0x12 && a.palette[7].g == 0xAB && a.palette[7].b == 0xEF;
        a.chooseColor(7);
        a.draftColor = {120, 1, 1};
        a.popupKey(VK_ESCAPE);
        ok = ok && a.panelKind == App::PanelKind::Tool && a.palette[7].r == 0x12;
        a.closePanel();
        a.closeDocument(a.active);
        ok = ok && a.closePrompt == 999;
        a.paint();
        a.answerClosePrompt(0);
        ok = ok && !a.closePrompt && a.doc() && a.doc()->history.current().size() == 1;
        a.openPanel();
        auto bar = a.toolbar();
        a.down((bar.left + bar.right) / 2, bar.top + a.toolsTop() + 3 * 46 + 20);
        ok = ok && a.tool == 3 && !a.panel;
        a.tool = 1;
        a.openPanel();
        a.down(x + 100, y + 100);
        ok = ok && !a.panel && a.gesture == App::Gesture::Draw;
        a.cancelGesture();
        a.paint();
        const auto cachedStroke = a.doc()->history.current().front();
        ok = ok && a.inkTiles.matches(a.doc()->id, cachedStroke.page, cachedStroke);
        a.tool = 0;
        a.down(x, y);
        a.move(x + 15, y + 5);
        a.finishGesture();
        a.paint();
        auto rasterMatches = [&] {
            const auto &stroke = a.doc()->history.current().front();
            return a.inkTiles.matches(a.doc()->id, stroke.page, stroke);
        };
        ok = ok && rasterMatches() &&
             a.doc()->history.current().front().points.identity() != cachedStroke.points.identity();
        a.undo(false);
        a.paint();
        ok = ok && rasterMatches() &&
             a.doc()->history.current().front().points.identity() == cachedStroke.points.identity();
        a.undo(true);
        a.paint();
        ok = ok && rasterMatches();
        a.selected = cachedStroke.id;
        a.deleteSelected();
        ok = ok && a.doc()->history.current().empty();
        a.tool = 5;
        a.openPanel();
        SendMessageW(a.panel, WM_PAINT, 0, 0);
        const Kind smokeShapes[] = {Kind::Rectangle, Kind::Ellipse, Kind::Line, Kind::Arrow};
        const int smokeGlyphs[] = {5, 9, 10, 11};
        for (int i = 0; i < 4; ++i) {
            a.panelInput(46 + (i % 2) * 54, 284 + (i / 2) * 42);
            ok = ok && a.shapeKind == smokeShapes[i] && a.toolbarGlyph(5) == smokeGlyphs[i];
            a.paint();
        }
        a.closePanel();
        // Search UI and pointer selection must stay outside ink history/recovery.
        smokeReport << "before-search: " << ok << '\n';
        a.tool = 0;
        a.doc()->scroll = 0;
        a.doc()->horizontal = 0;
        a.doc()->page = 0;
        auto textPage = std::make_shared<PageText>();
        textPage->page = 0;
        const std::u32string smokeText = U"Hello world";
        for (size_t i = 0; i < smokeText.size(); ++i) {
            const double left = 100 + i * 8.0;
            textPage->characters.push_back({smokeText[i], {left, 100, left + 7, 112}, smokeText[i] != U' '});
        }
        a.doc()->textCache[0] = textPage;
        const auto historyBeforeText = a.doc()->history.fingerprint();
        const double tx = a.pageLeft(0), ty = a.header() + a.topOf(0);
        a.down(tx + 102 * a.doc()->scale, ty + 106 * a.doc()->scale);
        ok = ok && a.gesture == App::Gesture::Text && !a.selected;
        a.move(tx + 184 * a.doc()->scale, ty + 106 * a.doc()->scale);
        a.finishGesture();
        ok = ok && selectedText(*textPage, a.doc()->selectionFirst, a.doc()->selectionLast) == L"Hello world" &&
             a.doc()->history.fingerprint() == historyBeforeText;
        const auto searchToolbar = a.toolbar();
        const double searchToolY = searchToolbar.top + a.toolsTop() + 9 * 46 + 12 - a.panelScroll + 21;
        ok = ok && a.toolHit((searchToolbar.left + searchToolbar.right) / 2, searchToolY) == 9 && a.toolbarGlyph(9) == 14;
        a.down((searchToolbar.left + searchToolbar.right) / 2, searchToolY);
        ok = ok && a.searchVisible && a.tool == 0;
        smokeReport << "toolbar-search: " << ok << " hit=" << a.toolHit((searchToolbar.left + searchToolbar.right) / 2, searchToolY)
                    << " visible=" << a.searchVisible << '\n';
        SetWindowTextW(a.searchEdit, L"world");
        a.searchKey('A', true, false);
        DWORD selectionStart{}, selectionEnd{};
        SendMessageW(a.searchEdit, EM_GETSEL, reinterpret_cast<WPARAM>(&selectionStart), reinterpret_cast<LPARAM>(&selectionEnd));
        ok = ok && selectionStart == 0 && selectionEnd == 5;
        RECT searchFieldPixels{};
        GetWindowRect(a.searchEdit, &searchFieldPixels);
        MapWindowPoints(nullptr, h, reinterpret_cast<POINT *>(&searchFieldPixels), 2);
        const auto searchArrow = a.searchButton(0);
        ok = ok && std::abs((searchFieldPixels.top + searchFieldPixels.bottom) / 2.0 -
                            (searchArrow.top + searchArrow.bottom) / 2.0 * a.dpi()) <= 1.5 &&
             a.searchButton(0).left - a.searchField().right <= 8 &&
             a.searchField().right - a.searchCountBox().right == 10 &&
             a.searchCountBox().right - a.searchCountBox().left == 66 &&
             a.searchCountBox().left * a.dpi() - searchFieldPixels.right >= 5 * a.dpi();
        smokeReport << "search-layout: " << ok << " selection=" << selectionStart << ',' << selectionEnd
                    << " edit-center=" << (searchFieldPixels.top + searchFieldPixels.bottom) / 2.0
                    << " arrow-center=" << (searchArrow.top + searchArrow.bottom) / 2.0 * a.dpi() << '\n';
        a.restartSearch();
        ok = ok && a.searchVisible && a.doc()->query == L"world";
        a.doc()->pendingSearch = true;
        a.doc()->textTicket = 888;
        auto searchResult = std::make_shared<Result>();
        searchResult->type = Result::Type::Text;
        searchResult->document = a.doc()->id;
        searchResult->textTicket = 888;
        searchResult->textPage = 0;
        searchResult->text = textPage;
        searchResult->matches = findText(*textPage, L"world");
        a.result(searchResult);
        ok = ok && a.doc()->matches.size() == 1 && a.doc()->searchIndex == 0;
        a.paint();
        SetWindowTextW(a.searchEdit, L"Hello");
        a.restartSearch();
        a.result(searchResult); // Old query's callback must not restore its highlights.
        ok = ok && a.doc()->matches.empty() && a.doc()->query == L"Hello";
        SendMessageW(a.searchEdit, WM_KEYDOWN, VK_ESCAPE, 0);
        ok = ok && !a.searchVisible && a.doc()->query.empty();
        a.doc()->textCache.clear();
        a.doc()->selectionPage = -1;
        a.doc()->scroll = 0;
        SetWindowTextW(a.pageEdit, L"2");
        a.submitEdit(a.pageEdit, true);
        ok = ok && a.doc()->page == 1;
        a.setScale(1.25);
        a.paint();
        a.tool = 1;
        a.down(a.pageLeft(a.doc()->page) + 100, a.header() + 80);
        a.move(a.pageLeft(a.doc()->page) + 120, a.header() + 90);
        a.finishGesture();
        a.closeDocument(a.active);
        ok = ok && a.closePrompt == 999;
        a.answerClosePrompt(1);
        ok = ok && a.sessions.empty();
        a.sessions.clear();
        a.active = -1;
        smokeReport << "before-split: " << ok << '\n';
        Session transfer;
        transfer.id = a.nextDocument++;
        transfer.path = std::filesystem::absolute(L"split-window-test.pdf");
        transfer.pages = {{595, 842}, {595, 842}};
        transfer.loading = false;
        transfer.fit = false;
        transfer.scale = .75;
        transfer.scroll = 120;
        transfer.history.reset({});
        transfer.history.commit({{++a.nextStroke, 0, Kind::Ink, {0, 0, 0, 255}, 2,
                                  {{10, 10, 2}, {20, 20, 2}}}});
        const auto transferId = transfer.id;
        const auto transferPath = transfer.path;
        const auto transferHistory = transfer.history.fingerprint();
        a.sessions.push_back(std::move(transfer));
        a.active = 0;
        a.layout();
        RECT originalBounds{};
        GetWindowRect(h, &originalBounds);
        // The real client message path distinguishes a title click from a window drag.
        const LPARAM titlePoint = MAKELPARAM(int((a.fileLeft() + 60) * a.dpi()), int(20 * a.dpi()));
        SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, titlePoint);
        ok = ok && a.titlePressed && !a.panel;
        SendMessageW(h, WM_LBUTTONUP, 0, titlePoint);
        ok = ok && !a.titlePressed && a.panel && a.panelKind == App::PanelKind::Files &&
             GetWindow(a.panel, GW_OWNER) == h && a.mergeInsert == -1;
        SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, titlePoint);
        SendMessageW(h, WM_LBUTTONUP, 0, titlePoint);
        ok = ok && !a.panel; // A second click closes the same list.
        SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, titlePoint);
        SendMessageW(h, WM_MOUSEMOVE, MK_LBUTTON, titlePoint);
        ok = ok && a.titlePressed && !a.panel;
        SendMessageW(h, WM_MOUSEMOVE, MK_LBUTTON,
                     MAKELPARAM(int((a.fileLeft() + 90) * a.dpi()), int(28 * a.dpi())));
        ok = ok && !a.titlePressed && !a.panel && GetCapture() != h;
        SendMessageW(h, WM_LBUTTONUP, 0, titlePoint);
        ok = ok && !a.panel;
        SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, titlePoint);
        SendMessageW(h, WM_KEYDOWN, VK_ESCAPE, 0);
        SendMessageW(h, WM_LBUTTONUP, 0, titlePoint);
        ok = ok && !a.titlePressed && !a.panel;
        smokeReport << "file-title-click-and-drag: " << ok << '\n';
        // A click (including the former split-button position) only activates the file.
        a.fileMenu();
        const LPARAM filePoint = MAKELPARAM(int((a.popupWidth() - 54) * a.dpi()), int(73 * a.dpi()));
        SendMessageW(a.panel, WM_LBUTTONDOWN, MK_LBUTTON, filePoint);
        SendMessageW(a.panel, WM_LBUTTONUP, 0, filePoint);
        ok = ok && a.sessions.size() == 1 && App::detached.empty();
        a.fileMenu();
        auto popup = a.panel;
        const auto splitShortcuts = a.shortcuts;
        a.shortcuts.assign(0, {'Q', 1});
        SendMessageW(popup, WM_LBUTTONDOWN, MK_LBUTTON, filePoint);
        SendMessageW(popup, WM_MOUSEMOVE, MK_LBUTTON, filePoint); // Below the drag threshold.
        ok = ok && a.sessions.size() == 1 && a.fileDragCommand == 1000;
        POINT dragOut{int((a.popupWidth() + 40) * a.dpi()), int(73 * a.dpi())};
        ClientToScreen(popup, &dragOut);
        SendMessageW(popup, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(int((a.popupWidth() + 40) * a.dpi()), int(73 * a.dpi())));
        auto *split = App::detached.empty() ? nullptr : App::detached.back().get();
        smokeReport << "split-created: " << bool(split) << " original-documents=" << a.sessions.size() << '\n';
        ok = ok && split && a.sessions.empty() && split->engine == a.engine &&
             split->doc()->id == transferId && split->doc()->history.dirty() &&
             split->doc()->history.cursor == 1 && split->doc()->history.fingerprint() == transferHistory &&
             split->doc()->scale == .75 && split->doc()->scroll == 120;
        if (split)
            smokeReport << "split-state: " << ok << " scale=" << split->doc()->scale
                        << " scroll=" << split->doc()->scroll << " cursor=" << split->doc()->history.cursor << '\n';
        if (split) {
            ok = ok && split->shortcuts.match({'Q', 1}) == 1;
            split->runCommand(9);
            const auto settingsPanel = split->panel;
            a.shortcuts = splitShortcuts;
            a.savePreferences();
            ok = ok && split->shortcuts.match({'O', 1}) == 1 && !split->shortcuts.match({'Q', 1}) &&
                 split->panel == settingsPanel && split->panelKind == App::PanelKind::Settings;
            split->closePanel();
            smokeReport << "settings-multiple-windows: " << ok << '\n';
            RECT splitBounds{};
            GetWindowRect(split->window, &splitBounds);
            ok = ok && splitBounds.right - splitBounds.left == originalBounds.right - originalBounds.left &&
                 splitBounds.bottom - splitBounds.top == originalBounds.bottom - originalBounds.top;
            ok = ok && dragOut.x - splitBounds.left == (splitBounds.right - splitBounds.left) / 4 &&
                 dragOut.y - splitBounds.top == LONG(split->header() * split->dpi() / 2);
            smokeReport << "split-pointer-anchor: " << ok << '\n';
            a.open(transferPath);
            ok = ok && a.sessions.empty() && split->sessions.size() == 1 && App::lastActive == split;
            smokeReport << "reopen-split: " << ok << '\n';
            auto routed = std::make_shared<Result>();
            routed->type = Result::Type::Text;
            routed->document = transferId;
            routed->textPage = 0;
            routed->textTicket = split->doc()->textTicket = a.nextTextTicket++;
            routed->text = textPage;
            App::brokerProc(App::broker, resultMessage, 0,
                            reinterpret_cast<LPARAM>(new std::shared_ptr<Result>(routed)));
            ok = ok && split->doc()->textCache.contains(0);
            smokeReport << "routed-result: " << ok << '\n';
            split->undo(false);
            ok = ok && split->doc()->history.current().empty();
            split->undo(true);
            ok = ok && split->doc()->history.fingerprint() == transferHistory;
            smokeReport << "split-undo: " << ok << '\n';

            // Exercise discovery on every attached display, using real signed desktop coordinates.
            std::vector<HMONITOR> monitors;
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
                reinterpret_cast<std::vector<HMONITOR> *>(data)->push_back(monitor);
                return TRUE;
            }, reinterpret_cast<LPARAM>(&monitors));
            for (size_t display = 0; display < monitors.size(); ++display) {
                MONITORINFO info{sizeof(MONITORINFO)};
                GetMonitorInfoW(monitors[display], &info);
                SetWindowPos(h, HWND_TOP, info.rcWork.left + 24, info.rcWork.top + 24,
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                SetWindowPos(split->window, HWND_TOP, info.rcWork.left + 24, info.rcWork.top + 24,
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                POINT displayTitle{int((a.fileLeft() + 70) * a.dpi()), int(20 * a.dpi())};
                ClientToScreen(h, &displayTitle);
                const bool discovered = split->findMergeTargetAt(displayTitle) == &a;
                smokeReport << "display=" << display << " origin=" << info.rcWork.left << ',' << info.rcWork.top
                            << " dpi=" << GetDpiForWindow(h) << " title=" << displayTitle.x << ',' << displayTitle.y
                            << " discovered=" << discovered << '\n';
                if (!discovered) {
                    for (HWND other = GetTopWindow(nullptr); other; other = GetWindow(other, GW_HWNDNEXT)) {
                        RECT box{};
                        GetWindowRect(other, &box);
                        if (other == split->window || !IsWindowVisible(other) || !PtInRect(&box, displayTitle))
                            continue;
                        char name[128]{};
                        GetClassNameA(other, name, int(std::size(name)));
                        smokeReport << "  covering-class=" << name << " bounds=" << box.left << ',' << box.top
                                    << ',' << box.right << ',' << box.bottom << '\n';
                        if (other == h)
                            break;
                    }
                }
                ok = discovered && ok;
                SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
                const ULONGLONG hoverTime = 1000 + display * 2000;
                split->updateMergeTarget(displayTitle, hoverTime);
                split->updateMergeTarget(displayTitle, hoverTime + 300);
                const bool expanded = a.panel && a.mergeSource == split->window && split->mergePreview;
                ok = expanded && ok;
                if (expanded) {
                    POINT displayDrop{int(100 * a.dpi()), int(73 * a.dpi())};
                    ClientToScreen(a.panel, &displayDrop);
                    const HWND oldSource = split->window;
                    split->endWindowMove(displayDrop, false);
                    MSG request{};
                    const bool queued = PeekMessageW(&request, App::broker, mergeWindowsMessage,
                                                     mergeWindowsMessage, PM_REMOVE);
                    if (queued)
                        DispatchMessageW(&request);
                    ok = ok && queued && !IsWindow(oldSource) && a.sessions.size() == 1 &&
                         a.doc()->id == transferId && a.doc()->history.fingerprint() == transferHistory;
                    if (queued && !IsWindow(oldSource))
                        if (auto *newSource = a.detachDocument(a.active))
                            split = newSource;
                } else
                    split->endWindowMove(displayTitle, true);
                smokeReport << "display=" << display << " expand-and-merge=" << (expanded && ok) << '\n';
            }
            SetWindowPos(h, nullptr, originalBounds.left, originalBounds.top,
                         originalBounds.right - originalBounds.left, originalBounds.bottom - originalBounds.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            SetWindowPos(split->window, nullptr, splitBounds.left, splitBounds.top,
                         splitBounds.right - splitBounds.left, splitBounds.bottom - splitBounds.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            ShowWindow(h, SW_HIDE);
            ShowWindow(split->window, SW_HIDE);

            // Discover the destination through the actual visible z-order, with the source covering it.
            ShowWindow(h, SW_SHOWNOACTIVATE);
            SetWindowPos(split->window, HWND_TOP, originalBounds.left, originalBounds.top, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            POINT visibleTitle{int((a.fileLeft() + 70) * a.dpi()), int(20 * a.dpi())};
            ClientToScreen(h, &visibleTitle);
            ok = ok && split->findMergeTargetAt(visibleTitle) == &a;
            HWND overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | WS_VISIBLE,
                                          visibleTitle.x - 4, visibleTitle.y - 4, 24, 24,
                                          nullptr, nullptr, instance, nullptr);
            ok = ok && overlay && split->findMergeTargetAt(visibleTitle) == nullptr;
            HRGN narrowRegion = CreateRectRgn(0, 0, 24, 2);
            const bool narrowSet = SetWindowRgn(overlay, narrowRegion, FALSE) != 0;
            if (!narrowSet)
                DeleteObject(narrowRegion);
            ok = ok && narrowSet && split->findMergeTargetAt(visibleTitle) == &a;
            HRGN cutoutRegion = CreateRectRgn(0, 0, 24, 24);
            HRGN hole = CreateRectRgn(2, 2, 10, 10);
            const bool complexRegion = CombineRgn(cutoutRegion, cutoutRegion, hole, RGN_DIFF) == COMPLEXREGION;
            DeleteObject(hole);
            const bool cutoutSet = SetWindowRgn(overlay, cutoutRegion, FALSE) != 0;
            if (!cutoutSet)
                DeleteObject(cutoutRegion);
            ok = ok && complexRegion && cutoutSet && split->findMergeTargetAt(visibleTitle) == &a;
            SetWindowRgn(overlay, nullptr, FALSE);
            ok = ok && split->findMergeTargetAt(visibleTitle) == nullptr;
            SetWindowLongPtrW(overlay, GWL_EXSTYLE, WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);
            ok = ok && split->findMergeTargetAt(visibleTitle) == &a;
            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            split->updateMergeTarget(visibleTitle, 1000);
            ok = ok && split->mergeTarget == h && split->mergePreview && a.mergeSource == split->window;
            const HWND foregroundBeforeMenu = GetForegroundWindow();
            split->updateMergeTarget(visibleTitle, 1300);
            const HWND mergePanel = a.panel;
            ShowWindow(mergePanel, SW_SHOWNOACTIVATE);
            const auto above = [](HWND upper, HWND lower) {
                for (HWND next = GetWindow(upper, GW_HWNDNEXT); next; next = GetWindow(next, GW_HWNDNEXT))
                    if (next == lower)
                        return true;
                return false;
            };
            ok = ok && mergePanel && !GetWindow(mergePanel, GW_OWNER) &&
                 (GetWindowLongPtrW(mergePanel, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
                 !(GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
                 !(GetWindowLongPtrW(split->window, GWL_EXSTYLE) & WS_EX_TOPMOST) &&
                 above(mergePanel, split->window) && above(split->window, h) &&
                 GetForegroundWindow() == foregroundBeforeMenu;
            a.paintPanel();
            bool blueLine = false;
            const int lineX = int(a.popupWidth() * a.dpi() / 2);
            const int lineY = int(a.mergeInsertionLineY() * a.dpi());
            for (int dy = -2; dy <= 2; ++dy) {
                const COLORREF pixel = GetPixel(a.popupDC, lineX, lineY + dy);
                blueLine = blueLine || (pixel != CLR_INVALID && GetBValue(pixel) > 180 &&
                                       int(GetBValue(pixel)) - GetRValue(pixel) > 120 &&
                                       int(GetBValue(pixel)) - GetGValue(pixel) > 70);
            }
            ok = ok && a.mergeInsert == 0 && blueLine;
            smokeReport << "merge-menu-z-order-and-blue-line: " << ok << '\n';
            split->endWindowMove(visibleTitle, true);
            ok = ok && !IsWindow(mergePanel) && a.mergeInsert == -1;
            DestroyWindow(overlay);
            ShowWindow(h, SW_HIDE);
            ShowWindow(split->window, SW_HIDE);
            SetWindowPos(split->window, nullptr, splitBounds.left, splitBounds.top, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            smokeReport << "merge-visible-target-discovery: " << ok << '\n';

            // Hover delay, stable popup allocation, feedback and cancellation on hidden test windows.
            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            const auto beforeFields = a.fieldTextWrites;
            POINT title{int((a.fileLeft() + 80) * a.dpi()), int(20 * a.dpi())};
            ClientToScreen(h, &title);
            split->beginMergeHover(a, 1000);
            split->updateMergeTarget(title, 1299);
            ok = ok && !a.panel && a.mergeSource == split->window && split->mergePreview;
            split->updateMergeTarget(title, 1300);
            const HWND expanded = a.panel;
            const double hoverStart = inputTime();
            for (int i = 0; i < 500; ++i)
                split->updateMergeTarget(title, 1301 + i);
            smokeReport << "merge-hover-500-ms: " << (inputTime() - hoverStart) * 1000 << '\n';
            ok = ok && expanded && expanded == a.panel && a.fieldTextWrites == beforeFields;
            BYTE alpha{};
            DWORD flags{};
            COLORREF key{};
            ok = ok && GetLayeredWindowAttributes(split->window, &key, &alpha, &flags) && alpha == 190;
            RECT previewBounds{};
            GetWindowRect(split->window, &previewBounds);
            ok = ok && previewBounds.right - previewBounds.left == LONG(split->moveSize.cx * .94) &&
                 previewBounds.bottom - previewBounds.top == LONG(split->moveSize.cy * .94);
            split->doc()->fit = true;
            split->layout();
            ok = ok && split->doc()->scale == .75 && split->doc()->scroll == 120;
            split->doc()->fit = false;
            POINT drop{int(100 * a.dpi()), int(73 * a.dpi())};
            ClientToScreen(a.panel, &drop);
            split->endWindowMove(drop, true);
            ok = ok && !a.panel && !a.mergeSource && !split->mergePreview && split->sessions.size() == 1 &&
                 !(GetWindowLongPtrW(split->window, GWL_EXSTYLE) & WS_EX_LAYERED);
            GetWindowRect(split->window, &previewBounds);
            ok = ok && previewBounds.right - previewBounds.left == split->moveSize.cx &&
                 previewBounds.bottom - previewBounds.top == split->moveSize.cy;
            smokeReport << "merge-cancel: " << ok << '\n';

            // Dropping before expansion or outside the list must leave the source alive.
            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            split->beginMergeHover(a, 2000);
            split->endWindowMove(title, false);
            ok = ok && split->sessions.size() == 1 && a.sessions.empty();
            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            split->beginMergeHover(a, 3000);
            split->updateMergeTarget(title, 3300);
            split->endWindowMove({-32000, -32000}, false);
            ok = ok && split->sessions.size() == 1 && !a.panel;

            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            split->beginMergeHover(a, 3400);
            split->updateMergeTarget({-32000, -32000}, 3500);
            ok = ok && !split->mergeTarget && !split->mergePreview && !a.mergeSource;
            split->beginMergeHover(a, 3600);
            split->updateMergeTarget(title, 3899);
            ok = ok && !a.panel; // Leaving the title resets the full 300 ms delay.
            split->endWindowMove(title, true);

            // A busy document prevents the whole-window transfer (no partial migration).
            Session additional;
            additional.id = a.nextDocument++;
            additional.path = L"merge-additional.pdf";
            additional.pages = {{595, 842}};
            additional.loading = false;
            additional.fit = false;
            additional.history.reset({});
            const auto additionalId = additional.id;
            split->sessions.push_back(std::move(additional));
            split->sessions.back().saving = true;
            ok = !a.mergeWindow(*split) && ok;
            split->sessions.back().saving = false;
            ok = ok && split->sessions.size() == 2 && a.sessions.empty();

            Session resident;
            resident.id = a.nextDocument++;
            resident.path = std::filesystem::absolute(L"merge-existing.pdf");
            resident.pages = {{595, 842}};
            resident.loading = false;
            resident.fit = false;
            resident.history.reset({});
            const auto residentId = resident.id;
            a.sessions.push_back(std::move(resident));
            Session tail;
            tail.id = a.nextDocument++;
            tail.path = std::filesystem::absolute(L"merge-existing-last.pdf");
            tail.pages = {{595, 842}};
            tail.loading = tail.fit = false;
            tail.history.reset({});
            const auto tailId = tail.id;
            a.sessions.push_back(std::move(tail));
            a.active = 0;
            a.layout();
            SendMessageW(split->window, WM_ENTERSIZEMOVE, 0, 0);
            split->beginMergeHover(a, 4000);
            split->updateMergeTarget(title, 4300);
            ok = ok && a.mergeInsertionAt(10) == 0 && a.mergeInsertionAt(54) == 0 &&
                 a.mergeInsertionAt(87) == 1 && a.mergeInsertionAt(145) == 2;
            drop = {int(100 * a.dpi()), int(87 * a.dpi())};
            ClientToScreen(a.panel, &drop);
            split->updateMergeTarget(drop, 4350);
            ok = ok && a.mergeInsert == 1 && a.mergeInsertionLineY() == 102;
            a.menuScroll = 20;
            ok = ok && a.mergeInsertionAt(67) == 1 && a.mergeInsertionLineY() == 82;
            a.menuScroll = 0;
            const HWND insertionPanel = a.panel;
            for (int i = 0; i < 100; ++i)
                split->updateMergeTarget(drop, 4351 + i);
            ok = ok && a.panel == insertionPanel && a.mergeInsert == 1;
            const HWND mergedWindow = split->window;
            split->endWindowMove(drop, false);
            MSG mergeRequest{};
            const bool queued = PeekMessageW(&mergeRequest, App::broker, mergeWindowsMessage, mergeWindowsMessage, PM_REMOVE);
            if (queued)
                DispatchMessageW(&mergeRequest);
            ok = ok && queued && !IsWindow(mergedWindow) && a.sessions.size() == 4 && a.active == 1 &&
                 a.doc()->id == transferId && a.doc()->history.fingerprint() == transferHistory &&
                 a.doc()->textCache.contains(0) && a.doc()->scale == .75 && a.doc()->scroll == 120 &&
                 a.sessions.front().id == residentId && a.sessions[2].id == additionalId &&
                 a.sessions.back().id == tailId;
            a.undo(false);
            ok = ok && a.doc()->history.current().empty();
            a.undo(true);
            ok = ok && a.doc()->history.fingerprint() == transferHistory;
            smokeReport << "merge-drop-and-history: " << ok << '\n';

            // System maximize and F11 fullscreen both detach at 60%, including the follow-up move size.
            ShowWindow(h, SW_MAXIMIZE);
            RECT maximizedBounds{};
            GetWindowRect(h, &maximizedBounds);
            const int beforeMaxSplit = a.active;
            auto *maxSplit = a.detachDocument(a.active);
            if (maxSplit) {
                RECT smallBounds{};
                GetWindowRect(maxSplit->window, &smallBounds);
                ok = ok && IsZoomed(h) && !a.fullscreen && !IsZoomed(maxSplit->window) &&
                     smallBounds.right - smallBounds.left == LONG((maximizedBounds.right - maximizedBounds.left) * .6) &&
                     smallBounds.bottom - smallBounds.top == LONG((maximizedBounds.bottom - maximizedBounds.top) * .6);
                SendMessageW(maxSplit->window, WM_ENTERSIZEMOVE, 0, 0);
                ok = ok && maxSplit->moveSize.cx == smallBounds.right - smallBounds.left &&
                     maxSplit->moveSize.cy == smallBounds.bottom - smallBounds.top;
                maxSplit->endWindowMove({-32000, -32000}, true);
                ok = a.mergeWindow(*maxSplit, beforeMaxSplit) && ok;
            } else
                ok = false;
            ShowWindow(h, SW_RESTORE);
            smokeReport << "split-maximized-size: " << ok << '\n';

            // Fullscreen detachment uses 60% per dimension, leaving the source fullscreen.
            a.toggleFullscreen();
            ok = ok && (GetWindowLongPtrW(h, GWL_STYLE) & WS_HSCROLL);
            RECT fullBounds{};
            GetWindowRect(h, &fullBounds);
            a.down(a.fileLeft() + 20, 2); // Reveal the F11 header, just as a real file-list drag does.
            a.fileMenu();
            double activeRowY = 16;
            for (const auto &row : a.menuRows) {
                if (row.command == 1000 + a.active) {
                    activeRowY += a.menuRowHeight(row) / 2;
                    break;
                }
                activeRowY += a.menuRowHeight(row);
            }
            const size_t childrenBefore = App::detached.size();
            const HWND fullMenu = a.panel;
            SendMessageW(fullMenu, WM_LBUTTONDOWN, MK_LBUTTON,
                         MAKELPARAM(int(100 * a.dpi()), int(activeRowY * a.dpi())));
            SendMessageW(fullMenu, WM_MOUSEMOVE, MK_LBUTTON,
                         MAKELPARAM(int((a.popupWidth() + 40) * a.dpi()), int(activeRowY * a.dpi())));
            auto *resplit = App::detached.size() > childrenBefore ? App::detached.back().get() : nullptr;
            if (resplit) {
                RECT smallBounds{};
                GetWindowRect(resplit->window, &smallBounds);
                ok = ok && a.fullscreen && !resplit->fullscreen &&
                     smallBounds.right - smallBounds.left == LONG((fullBounds.right - fullBounds.left) * .6) &&
                     smallBounds.bottom - smallBounds.top == LONG((fullBounds.bottom - fullBounds.top) * .6);
                split = resplit;
            } else
                ok = false;
            a.toggleFullscreen();
            smokeReport << "split-fullscreen-size: " << ok << '\n';
            ok = ok && (GetWindowLongPtrW(h, GWL_STYLE) & WS_HSCROLL);
            a.closeWindow();
            ok = ok && IsWindow(split->window) && split->engine && App::windows.size() == 1;
            smokeReport << "close-original: " << ok << " windows=" << App::windows.size() << '\n';
            split->closeWindow();
            ok = ok && split->closePrompt == transferId;
            smokeReport << "split-prompt: " << ok << " prompt=" << split->closePrompt << " expected=" << transferId << '\n';
            const auto dispatchOpen = [&] {
                MSG incoming{};
                if (!PeekMessageW(&incoming, App::broker, openDocumentsMessage, openDocumentsMessage, PM_REMOVE))
                    return false;
                DispatchMessageW(&incoming);
                return true;
            };
            ok = forwardOpen(App::broker, {}) && dispatchOpen() && App::deferredOpens.size() == 1 &&
                 App::pendingOpenRequests == 1 && ok;
            split->answerClosePrompt(0);
            ok = ok && IsWindow(split->window) && split->doc()->history.dirty();
            smokeReport << "split-cancel-close: " << ok << '\n';
            App::brokerProc(App::broker, WM_TIMER, 1, 0);
            ok = dispatchOpen() && App::pendingOpenRequests == 0 && ok;
            split->closeWindow();
            split->answerClosePrompt(1);
            ok = ok && App::windows.empty();
        } else
            DestroyWindow(h);
        smokeReport << "completed: " << ok << '\n';
        return ok ? 0 : 3;
    }
    int argc = 0;
    auto argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i)
            a.open(argv[i]);
        LocalFree(argv);
    }
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return int(msg.wParam);
}
} // namespace pb
