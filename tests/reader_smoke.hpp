#pragma once
// Included inside pb after App. The runner creates a private desktop. All documents,
// storage and the shared monitor belong to this single test process.
static bool readerSmoke(App &a) {
    std::ofstream report("reader-results.txt");
    bool ok = true;
    auto check = [&](const char *name, bool result) {
        report << name << ": " << result << std::endl;
        ok &= result;
        return result;
    };
    auto until = [](auto ready) {
        const auto deadline = GetTickCount64() + 3500;
        do {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (ready()) return true;
            Sleep(5);
        } while (GetTickCount64() < deadline);
        return false;
    };
    auto dir = std::filesystem::current_path() /
               ("reader-fixture-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()));
    if (!std::filesystem::create_directory(dir)) return false;
    a.storage = App::sharedStorage = std::make_shared<Storage>(dir / "recovery");
    a.runtimeMonitor = App::sharedMonitor = std::make_shared<RuntimeMonitor>(dir / "diagnostics");
    auto path = dir / L"章节与链接.pdf", other = dir / L"独立书签.pdf";
    std::string kids;
    for (int i = 0; i < 36; ++i) kids += std::to_string(7 + i) + " 0 R ";
    std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R /Outlines 3 0 R >>",
        "<< /Type /Pages /Kids [" + kids + "] /Count 36 >>",
        "<< /Type /Outlines /First 4 0 R /Last 4 0 R /Count 1 >>",
        "<< /Title (First) /Parent 3 0 R /First 5 0 R /Last 5 0 R /Count -1 /Dest [7 0 R /Fit] >>",
        "<< /Title (Section) /Parent 4 0 R /Dest [11 0 R /XYZ 0 730 null] >>",
        "<< /Type /Annot /Subtype /Link /Rect [140 650 200 720] /A << /S /GoTo /D [14 0 R /Fit] >> >>"};
    for (int i = 0; i < 36; ++i)
        objects.push_back(std::string("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 43 0 R "
                                      "/Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >> ") +
                          (i ? ">>" : "/Annots [6 0 R] >>"));
    std::string content = "BT /F1 18 Tf 64 700 Td (Example) Tj ET";
    objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    std::ostringstream pdf;
    pdf << "%PDF-1.7\n";
    std::vector<size_t> offsets;
    for (size_t n = 0; n < objects.size(); ++n) {
        offsets.push_back(size_t(pdf.tellp()));
        pdf << n + 1 << " 0 obj\n" << objects[n] << "\nendobj\n";
    }
    auto xref = pdf.tellp();
    pdf << "xref\n0 " << objects.size() + 1 << "\n0000000000 65535 f \n";
    for (auto offset : offsets) pdf << std::setw(10) << std::setfill('0') << offset << " 00000 n \n";
    pdf << "trailer\n<< /Size " << objects.size() + 1 << " /Root 1 0 R >>\nstartxref\n" << xref << "\n%%EOF\n";
    for (auto &file : {path, other}) std::ofstream(file, std::ios::binary) << pdf.str();
    auto point = [&](double x, double y) { return MAKELPARAM(int(std::round(x * a.dpi())), int(std::round(y * a.dpi()))); };
    auto click = [&](double x, double y, UINT keys = 0) {
        SendMessageW(a.window, WM_LBUTTONDOWN, MK_LBUTTON | keys, point(x, y));
        SendMessageW(a.window, WM_LBUTTONUP, keys, point(x, y));
    };
    auto button = [&](int i) {
        auto r = a.readerButton(i);
        click((r.left + r.right) / 2, (r.top + r.bottom) / 2);
    };
    a.smoke = false;
    ShowWindow(a.window, SW_SHOW);
    SetWindowPos(a.window, nullptr, 0, 0, int(920 * a.dpi()), int(660 * a.dpi()), SWP_NOZORDER | SWP_NOMOVE);
    auto loaded = [&] { return a.doc() && !a.doc()->loading && !a.doc()->cache.empty(); };
    a.open(path);
    if (!check("open generated PDF", until(loaded))) return false;
    button(0);
    check("toggle outside file drag zone", a.sidebarWidth() > 0 && a.readerButton(0).right < a.fileLeft() &&
          a.doc()->reader.visible.size() == 1 && !a.titlePressed);
    click(19, a.listTop() + 18);
    check("expand nested outline", a.doc()->reader.visible.size() == 2);
    click(90, a.listTop() + 56);
    check("XYZ chapter position", a.doc()->page == 4 &&
          std::abs(a.doc()->scroll - a.topOf(4) - 112 * a.doc()->scale + 20) < 1);
    click(19, a.listTop() + 18);
    check("collapse nested outline", a.doc()->reader.visible.size() == 1);
    button(2);
    button(5);
    if (!check("bookmark without ink edits", a.doc()->reader.marks.size() == 1 && !a.doc()->history.dirty())) return false;
    auto mark = a.doc()->reader.marks.front();
    a.setScale(2);
    a.jump({0, 55, 80});
    double x = a.pageLeft(0) + 170 * a.doc()->scale;
    double y = a.header() + a.topOf(0) - a.doc()->scroll + 160 * a.doc()->scale;
    click(x, y);
    check("plain click", !a.doc()->reader.linkTicket && a.doc()->page == 0);
    SendMessageW(a.window, WM_LBUTTONDOWN, MK_CONTROL | MK_LBUTTON, point(x, y));
    SendMessageW(a.window, WM_MOUSEMOVE, MK_CONTROL | MK_LBUTTON, point(x + 24, y));
    SendMessageW(a.window, WM_LBUTTONUP, MK_CONTROL, point(x, y));
    check("Ctrl drag returns without opening", !a.doc()->reader.linkTicket && a.doc()->page == 0);
    SendMessageW(a.window, WM_LBUTTONDOWN, MK_CONTROL | MK_LBUTTON, point(x, y));
    SendMessageW(a.window, WM_LBUTTONUP, 0, point(x, y));
    check("Ctrl released before mouse", !a.doc()->reader.linkTicket);
    click(x, y, MK_CONTROL);
    check("Ctrl click at zoom and scroll", until([&] { return a.doc()->page == 7; }));
    click(80, a.listTop() + 18);
    check("bookmark after zoom", a.doc()->page == 4 &&
          std::abs((a.doc()->scroll - a.topOf(4)) / a.doc()->scale - mark.offset) < .01);
    button(3);
    if (!check("render visible thumbnails", until([&] { return a.doc()->thumbnails.contains(4); }))) return false;
    check("lazy queue", a.doc()->thumbnails.size() <= 5 && a.doc()->thumbnails.at(4).cpu.width > 0);
    a.scroll(100, 55, a.listTop() + 40);
    click(80, a.listTop() + 45);
    check("thumbnail jump", a.doc()->page == 0 && a.doc()->reader.followedPage == 0);
    a.paint();
    for (int i = 1; i <= 10; ++i) {
        a.scroll(-6.35, 55, a.listTop() + 40);
        auto [first, end] = a.visibleRows();
        if (!until([&] { return a.doc()->thumbnails.contains(first) && a.doc()->thumbnails.contains(end - 1); })) {
            check("visible preview completion", false);
            break;
        }
    }
    check("bounded cache after scrolling", a.doc()->thumbnails.size() == ReaderNavigation::thumbnailLimit &&
          !a.doc()->thumbnails.contains(0) && a.doc()->page == 0);
    auto stale = std::make_shared<Result>();
    stale->document = a.doc()->id;
    stale->type = Result::Type::Thumbnail;
    stale->navigationTicket = 999999;
    stale->bitmap.page = 0;
    a.result(stale);
    check("stale preview ignored", !a.doc()->thumbnails.contains(0));
    stale->type = Result::Type::Link;
    stale->destination.page = 5;
    a.result(stale);
    check("stale link ignored", a.doc()->page == 0);
    a.railUntil = 0;
    auto r = a.rail();
    SendMessageW(a.window, WM_MOUSEMOVE, 0, point(r.left + 6, r.top + 10));
    check("hover rail", a.railHover);
    SendMessageW(a.window, WM_LBUTTONDOWN, MK_LBUTTON, point(r.left + 6, r.top + 10));
    SendMessageW(a.window, WM_MOUSEMOVE, MK_LBUTTON, point(200, r.bottom));
    check("captured rail drag", a.gesture == App::Gesture::Rail && std::abs(a.doc()->scroll - r.range) < .1);
    SendMessageW(a.window, WM_LBUTTONUP, 0, point(200, r.bottom));
    check("release and delayed hide", a.gesture == App::Gesture::None && !a.railHover && a.railUntil > inputTime());
    a.railUntil = 1;
    SendMessageW(a.window, WM_TIMER, 1, 0);
    check("rail hides", !a.railUntil);
    SetWindowPos(a.window, nullptr, 0, 0, int(680 * a.dpi()), int(450 * a.dpi()), SWP_NOZORDER | SWP_NOMOVE);
    for (bool left : {true, false}) {
        a.leftHand = left;
        for (bool moved : {false, true}) {
            a.toolbarMoved = moved;
            for (double anchor : {0., .5, 1.}) {
                a.toolbarAnchorX = anchor;
                auto bar = a.toolbar();
                check("narrow toolbar bounds", bar.left > a.sidebarWidth() && bar.right + 5 < a.rail().left &&
                      a.searchBox().left > a.sidebarWidth() && a.searchBox().right < a.rail().left);
            }
        }
    }
    a.toolbarMoved = false;
    a.toolbarDraggable = true;
    a.layout();
    auto grab = a.toolbar();
    a.down(grab.left + 30, grab.top + 12);
    a.move(a.width() + 300, grab.top + 12);
    check("actual toolbar drag stays inside", a.gesture == App::Gesture::Toolbar &&
          a.toolbar().right + 5 < a.rail().left && !a.toolbarContains(a.rail().left, grab.top + 20));
    a.finishGesture();
    a.scroll(3, 90, a.listTop() + 45);
    auto frames = a.paints;
    SendMessageW(a.window, WM_SIZE, SIZE_MINIMIZED, 0);
    a.requestPage();
    a.paint();
    check("minimize stops previews", a.doc()->reader.pendingThumbnail < 0 && a.paints == frames);
    RECT client{};
    GetClientRect(a.window, &client);
    SendMessageW(a.window, WM_SIZE, SIZE_RESTORED, MAKELPARAM(client.right, client.bottom));
    a.open(other);
    if (!check("open second", until(loaded))) return false;
    check("separate document state", a.doc()->reader.marks.empty() && !a.sidebarWidth());
    auto *child = a.detachDocument(0);
    if (!check("detach with reader state", child && child->sidebarWidth() &&
               child->doc()->reader.marks == std::vector<Bookmark>{mark})) return false;
    check("merge preserves sidebar", a.mergeWindow(*child) && a.doc()->path == path && a.sidebarWidth() > 0);
    a.closeDocument(a.active);
    a.open(path);
    if (!check("reopen", until(loaded))) return false;
    check("bookmark persisted", a.doc()->reader.marks == std::vector<Bookmark>{mark});
    button(0);
    button(2);
    click(a.sidebarWidth() - 24, a.listTop() + 17);
    a.storage->flush();
    check("delete bookmark", a.doc()->reader.marks.empty() && a.storage->readBookmarks(path).empty());
    button(0);
    SetWindowPos(a.window, nullptr, 0, 0, int(1050 * a.dpi()), int(640 * a.dpi()), SWP_NOZORDER | SWP_NOMOVE);
    a.jump({0});
    a.runCommand(45);
    a.runCommand(46);
    auto &s = *a.doc();
    check("fit spread", s.whole && s.spread && a.topOf(0) == a.topOf(1) && a.topOf(2) > a.topOf(1) &&
          s.rowWidth(0) <= a.paperRight() - a.paperLeft() + .1 && s.rowSize(0).h * s.scale <= a.bodyHeight());
    if (!check("text loaded on both pages", until([&] {
        return s.textCache.contains(0) && s.textCache.contains(1) &&
               s.textCache.at(0)->characters.size() >= 7 && s.textCache.at(1)->characters.size() >= 7;
    }))) return false;
    auto dragText = [&](bool reverse) {
        auto glyph = [&](int page, int index) {
            auto b = s.textCache.at(page)->characters[index].box;
            return point(a.pageLeft(page) + (b.l + b.r) * .5 * s.scale,
                         a.header() + a.topOf(page) - s.scroll + (b.t + b.b) * .5 * s.scale);
        };
        auto first = glyph(0, 0), last = glyph(1, 6);
        if (reverse) std::swap(first, last);
        SendMessageW(a.window, WM_LBUTTONDOWN, MK_LBUTTON, first);
        SendMessageW(a.window, WM_MOUSEMOVE, MK_LBUTTON, last);
        SendMessageW(a.window, WM_LBUTTONUP, 0, last);
        return a.selectionValue(s);
    };
    check("cross-page copy text", dragText(false) == L"Example\r\nExample");
    s.textCache.at(1)->copyAllowed = false;
    check("no copy with restricted page", a.selectionValue(s).empty());
    s.textCache.at(1)->copyAllowed = true;
    a.runCommand(42);
    check("highlight both lines", s.history.current().size() == 2 && s.history.current()[1].kind == Kind::Highlight);
    a.undo(false);
    check("single undo", s.history.current().empty());
    a.undo(true);
    button(0);
    button(4);
    a.paint();
    click(64, a.listTop() + 54);
    check("annotation sidebar jumps to right page", s.reader.notes.size() == 2 && a.selected && s.page == 1);
    a.undo(false);
    button(0);
    a.jump({0});
    check("reverse selection in reading order", dragText(true) == L"Example\r\nExample");
    a.runCommand(43);
    check("underline both lines", s.history.current().size() == 2 && s.history.current()[0].kind == Kind::Underline);
    a.undo(false);
    for (int turn = 1; turn <= 4; ++turn) {
        a.runCommand(41);
        auto q = turnedPoint({170, 160}, s.pages[0], s.rotation);
        double dx = a.pageLeft(0) + q.x * s.scale, dy = a.header() + a.topOf(0) - s.scroll + q.y * s.scale;
        auto p = a.pagePoint(dx, dy, 0);
        check("rotated hit test", s.rotation == turn % 4 && a.pageAt(dx, dy) == 0 &&
              std::abs(p.x - 170) < .01 && std::abs(p.y - 160) < .01);
        a.paint();
        click(dx, dy, MK_CONTROL);
        check("rotated Ctrl link", until([&] { return s.page == 7; }));
        SendMessageW(a.window, WM_SYSKEYDOWN, VK_LEFT, 1LL << 29);
        check("Alt left", s.page == 0 && s.rotation == turn % 4);
        SendMessageW(a.window, WM_XBUTTONUP, MAKEWPARAM(0, XBUTTON2), 0);
        check("mouse forward", s.page == 7);
        a.runCommand(48);
    }
    a.jump({2});
    check("new jump clears forward", s.reader.forward.empty());
    auto actual = printArea({72, 144}, 600, 600, 300, 300, false);
    auto fit = printArea({72, 144}, 300, 300, 300, 300, true);
    check("print sizing", actual.left == 150 && actual.bottom == 600 && fit.left == 75 && fit.bottom == 300);
    // Interact with our resource dialogs only. Cancel before entering PrintDlg.
    static bool masked, retryVisible, optionsChecked;
    auto dialogTimer = [](HWND owner, UINT, UINT_PTR id, DWORD) {
        HWND popup = GetLastActivePopup(owner);
        if (!popup || popup == owner) return;
        if (auto field = GetDlgItem(popup, 412)) {
            masked = (GetWindowLongW(field, GWL_STYLE) & ES_PASSWORD) != 0;
            wchar_t caption[64]{};
            GetDlgItemTextW(popup, 411, caption, 64);
            retryVisible = std::wstring(caption).find(L"密码错误") != std::wstring::npos;
            if (id == 901) SetWindowTextW(field, L"测试-password");
        } else if (GetDlgItem(popup, 421)) {
            optionsChecked = IsDlgButtonChecked(popup, 421) == BST_CHECKED &&
                             IsDlgButtonChecked(popup, 422) == BST_CHECKED;
        } else return;
        KillTimer(owner, id);
        PostMessageW(popup, WM_COMMAND, id == 901 ? IDOK : IDCANCEL, 0);
    };
    bool submitted = false;
    auto submit = [&](std::wstring_view secret) { submitted = secret == L"测试-password"; };
    SetTimer(a.window, 901, 30, dialogTimer);
    check("masked password retry", requestPassword(a.window, L"test.pdf", true, submit) &&
          submitted && masked && retryVisible);
    submitted = false;
    SetTimer(a.window, 902, 30, dialogTimer);
    check("password cancel", !requestPassword(a.window, L"test.pdf", false, submit) && !submitted && !retryVisible);
    SetTimer(a.window, 903, 30, dialogTimer);
    a.runCommand(40);
    check("print options cancel", optionsChecked && !s.outputBusy);
    a.runCommand(44);
    a.jump({5});
    a.rememberView();
    a.storage->flush();
    a.closeDocument(a.active);
    a.open(path);
    if (!check("reopen spread", until(loaded))) return false;
    check("restore rotated two-page position", a.doc()->page == 5 && a.doc()->rotation == 3 &&
          a.doc()->whole && a.doc()->spread);
    std::ifstream source(path, std::ios::binary);
    check("unchanged PDF", std::string(std::istreambuf_iterator<char>(source), {}) == pdf.str());
    return ok;
}
