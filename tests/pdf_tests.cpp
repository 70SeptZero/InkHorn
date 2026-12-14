#include "pdf_engine.hpp"
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <windows.h>
using namespace pb;
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void fixture(const std::filesystem::path &path, int pageCount = 1, int rotate = 0, bool withText = false, bool navigation = false, int permissions = 0) {
    std::string kids;
    for (int i = 0; i < pageCount; ++i)
        kids += std::to_string(3 + i * 2) + " 0 R ";
    std::vector<std::string> objects = {"<< /Type /Catalog /Pages 2 0 R >>",
                                        "<< /Type /Pages /Kids [" + kids + "] /Count " +
                                            std::to_string(pageCount) + " >>"};
    for (int i = 0; i < pageCount; ++i) {
        objects.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] /Rotate " +
                          std::to_string(rotate) + " /Resources << /Font << /F1 << /Type /Font /Subtype /Type1 /BaseFont /Helvetica >> >> >> /Contents " +
                          std::to_string(4 + i * 2) + " 0 R >>");
        const std::string content = withText ? "BT /F1 12 Tf 20 360 Td (Hello wrapped) Tj 0 -16 Td (world) Tj 0 -40 Td (Next paragraph) Tj ET" : "";
        objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "\nendstream");
    }
    if (navigation) {
        // Two pages. The first has a cropped, rotated link area, the second an XYZ target.
        objects[0] = "<< /Type /Catalog /Pages 2 0 R /Outlines 7 0 R /Dests << /Section [5 0 R /XYZ 40 300 null] >> >>";
        objects[2] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 300 400] /CropBox [10 20 290 380] "
                     "/Rotate 90 /Resources << >> /Contents 4 0 R /Annots [10 0 R 11 0 R 12 0 R 13 0 R 14 0 R 15 0 R 16 0 R 17 0 R] >>";
        objects.push_back("<< /Type /Outlines /First 8 0 R /Last 8 0 R /Count 2 >>");
        objects.push_back("<< /Title (Part) /Parent 7 0 R /Dest [3 0 R /XYZ 80 100 1] /First 9 0 R /Last 9 0 R /Count 1 >>");
        objects.push_back("<< /Title <FEFF7AE08282> /Parent 8 0 R /A << /S /GoTo /D /Section >> >>");
        for (const std::string action : {"/Dest /Section", "/A << /S /URI /URI (https://example.org/a?b=1) >>",
                                        "/A << /S /URI /URI (file:///C:/a.pdf) >>", "/A << /S /Launch /F (a.exe) >>",
                                        "/A << /S /JavaScript /JS (anything) >>", "/A << /S /GoToR /F (a.pdf) /D [1 /Fit] >>",
                                        "/F 2 /A << /S /URI /URI (http://example.org/) >>"}) {
            int x = int(objects.size() - 8) * 30;
            objects.push_back("<< /Type /Annot /Subtype /Link /Rect [" + std::to_string(x) + " 100 " +
                              std::to_string(x + 20) + " 120] " + action + " >>");
        }
        objects.push_back("<< /Type /Annot /Subtype /Text /Rect [80 170 100 200] /Contents (Check this) >>");
    }
    // Standalone one-page test document. Standard security revision 2, password "reader".
    std::string security;
    if (permissions) {
        const std::string user = permissions == -4 ?
            "5f7510cdc136a7b1698ce68e5cb4ee934f70aea5c4e45e083a9b2b6fb407e0ce" :
            "f9beb21455cbc51615cc00732578059eb2f376dc14c310e37fe5b3111096daf7";
        objects.push_back("<< /Filter /Standard /V 1 /R 2 /Length 40 /P " + std::to_string(permissions) +
                          " /O <8acf559770b1a156fa41d4cda10d1a14d2cab779e67fe7696ab739752a299062> /U <" + user + "> >>");
        security = " /Encrypt 5 0 R /ID [<30313233343536373839616263646566><30313233343536373839616263646566>]";
    }
    std::ostringstream pdf;
    pdf << "%PDF-1.7\n";
    std::vector<size_t> offsets{0};
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(size_t(pdf.tellp()));
        pdf << i + 1 << " 0 obj\n" << objects[i] << "\nendobj\n";
    }
    auto xref = pdf.tellp();
    pdf << "xref\n0 " << objects.size() + 1 << "\n0000000000 65535 f \n";
    for (size_t i = 1; i < offsets.size(); ++i) {
        pdf << std::setw(10) << std::setfill('0') << offsets[i] << " 00000 n \n";
    }
    pdf << "trailer\n<< /Size " << objects.size() + 1 << " /Root 1 0 R" << security << " >>\nstartxref\n"
        << xref << "\n%%EOF\n";
    std::ofstream file(path, std::ios::binary);
    file << pdf.str();
}
int main() {
    try {
        auto dir =
            std::filesystem::current_path() / ("inkhorn-test-" + std::to_string(GetCurrentProcessId()) +
                                               "-" + std::to_string(GetTickCount64()));
        std::filesystem::create_directories(dir);
        auto source = dir / "input.pdf", saved = dir / "notes.pdf";
        auto book = dir / L"中文路径-120页.pdf", bookSaved = dir / "book-notes.pdf";
        auto textSource = dir / "text.pdf", rotatedTextSource = dir / "rotated-text.pdf";
        fixture(source);
        fixture(book, 120, 90);
        fixture(textSource, 120, 0, true);
        fixture(rotatedTextSource, 1, 90, true);
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<std::shared_ptr<Result>> results;
        {
            PdfEngine engine([&](std::shared_ptr<Result> r) {
                {
                    std::lock_guard lock(mutex);
                    results.push_back(std::move(r));
                }
                cv.notify_one();
            });
            auto await = [&](Result::Type type) {
                std::unique_lock lock(mutex);
                require(cv.wait_for(lock, std::chrono::seconds(30), [&] { return !results.empty(); }),
                        "engine timeout");
                auto r = results.front();
                results.pop_front();
                if (r->type == Result::Type::Failed) {
                    int n = WideCharToMultiByte(CP_UTF8, 0, r->error.data(), int(r->error.size()), nullptr, 0,
                                                nullptr, nullptr);
                    std::string error(n, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, r->error.data(), int(r->error.size()), error.data(), n,
                                        nullptr, nullptr);
                    throw std::runtime_error(error);
                }
                require(r->type == type, "unexpected result type");
                return r;
            };
            auto navPath = dir / "navigation.pdf";
            fixture(navPath, 2, 0, true, true);
            engine.open(77, navPath);
            auto nav = await(Result::Type::Opened);
            require(nav->info.notes.size() == 1 && nav->info.notes[0].label.find(L"Check this") != std::wstring::npos,
                    "foreign note collection");
            const auto &outline = nav->info.chapters;
            require(outline.size() == 2 && outline[0].expanded && outline[1].depth == 1 &&
                    outline[1].title == L"章节" && outline[1].target.page == 1, "nested Unicode outline action");
            require(std::abs(outline[0].target.x - 80) < .01 && std::abs(outline[0].target.y - 70) < .01,
                    "rotated crop destination");
            auto link = [&](int index) {
                engine.link(77, 0, {90, 30. * index}, 123);
                auto r = await(Result::Type::Link);
                require(r->navigationTicket == 123, "link request id");
                return r;
            };
            auto direct = link(1);
            require(direct->destination.page == 1 && std::abs(direct->destination.x - 40) < .01 &&
                    std::abs(direct->destination.y - 100) < .01, "named link on cropped rotated page");
            require(link(2)->url == L"https://example.org/a?b=1", "HTTP link preserved");
            for (int i : {0, 3, 4, 5, 6, 7, 8}) {
                auto blocked = link(i);
                require(blocked->destination.page < 0 && blocked->url.empty(), "blocked or missing link");
            }
            for (auto bad : {L"ftp://example.org", L"javascript:alert(1)", L"file:///c:/file",
                             L"\\\\server\\path", L"http://", L"https:///a", L"http://a\\b", L"https://a\" -x",
                             L"http://a\nb", L" http://a", L"http://a@b", L"https://a:65536", L"shell:appsFolder"})
                require(!webLinkAllowed(bad), "invalid URL accepted");
            require(webLinkAllowed(L"HTTP://example.org:80") && webLinkAllowed(L"https://[::1]/"),
                    "valid web URLs");
            engine.thumbnail(77, 0, 19);
            auto thumb = await(Result::Type::Thumbnail);
            require(thumb->navigationTicket == 19 && thumb->bitmap.width == 320 &&
                    thumb->bitmap.height <= 320 && !thumb->bitmap.pixels.empty(), "bounded thumbnail");
            std::vector<Stroke> markup{
                {88, 1, Kind::Highlight, {255, 230, 0, 100}, 1, {{10, 100}, {150, 118}}},
                {89, 1, Kind::Underline, {10, 50, 200, 255}, 2, {{10, 130}, {150, 148}}}};
            engine.save(77, markup, "preserve-links");
            await(Result::Type::Saved);
            engine.close(77);
            engine.open(77, navPath);
            auto marked = await(Result::Type::Opened);
            require(marked->info.strokes.size() == 2 && marked->info.notes.size() == 1 &&
                    encode(marked->info.strokes[0]) == encode(markup[0]) &&
                    encode(marked->info.strokes[1]) == encode(markup[1]), "editable text markup round trip");
            require(marked->info.chapters.size() == 2 && link(1)->destination.page == 1 &&
                    !link(2)->url.empty(), "outline and links after PDF save/reopen");
            auto bytesOf = [](const std::filesystem::path &path) {
                std::ifstream file(path, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(file), {});
            };
            auto before = bytesOf(navPath);
            require(before.find("/Highlight") != std::string::npos && before.find("/Underline") != std::string::npos &&
                    before.find("/QuadPoints") != std::string::npos, "standard PDF markup types");
            engine.render(77, 1, 1, true);
            auto painted = await(Result::Type::Rendered);
            auto sample = [&](int x, int y, int channel) { return painted->bitmap.pixels.at((y * 300 + x) * 4 + channel); };
            require(sample(45, 110, 0) < 210 && sample(45, 110, 0) > 95 && sample(45, 110, 2) >= 245 &&
                    sample(45, 147, 2) < 50, "visible translucent highlight and underline");

            int calls = 0;
            size_t colored = 0;
            auto capture = [&](int page, Size points, const Bitmap &b) {
                require(page == 1 && points.w == 400 && points.h == 300 && b.width > b.height && !b.pixels.empty(),
                        "print range and rotation");
                ++calls;
                for (size_t i = 0; i < b.pixels.size(); i += 4)
                    if (b.pixels[i] != b.pixels[i + 2]) ++colored;
            };
            engine.print(77, markup, {1, 1, 1, false, capture});
            await(Result::Type::Printed);
            require(calls == 1 && colored == 0, "print without annotations");
            engine.print(77, {}, {1, 1, 1, true, capture});
            await(Result::Type::Printed);
            require(calls == 2 && colored == 0, "unsaved annotation removal when printing");
            engine.print(77, markup, {1, 1, 1, true, capture});
            await(Result::Type::Printed);
            require(calls == 3 && colored > 5000, "print live markup");
            engine.print(77, {}, {1, 2, 0, true, capture});
            await(Result::Type::OutputError);
            engine.exportClean(77, navPath);
            await(Result::Type::OutputError);
            auto clean = dir / "clean.pdf";
            engine.exportClean(77, clean);
            await(Result::Type::Exported);
            require(before == bytesOf(navPath) && link(1)->destination.page == 1, "export leaves active document unchanged");
            engine.close(77);
            engine.open(77, clean);
            auto cleaned = await(Result::Type::Opened);
            require(cleaned->info.strokes.empty() && cleaned->info.notes.empty() &&
                    cleaned->info.chapters.size() == 2 && !link(2)->url.empty(), "clean export retains navigation");
            engine.close(77);

            auto locked = dir / "locked.pdf", restricted = dir / "no-print.pdf";
            fixture(locked, 1, 0, false, false, -4);
            fixture(restricted, 1, 0, false, false, -8);
            engine.open(78, locked);
            require(await(Result::Type::Password)->error.empty(), "request password");
            engine.open(78, locked, L"wrong-test-input");
            require(!await(Result::Type::Password)->error.empty(), "retry incorrect password");
            engine.open(78, locked, L"reader");
            require(await(Result::Type::Opened)->info.printAllowed, "unlock protected PDF");
            markup[0].page = 0;
            engine.save(78, {markup[0]}, "encrypted");
            await(Result::Type::Saved);
            engine.close(78);
            engine.open(78, locked);
            await(Result::Type::Password);
            engine.open(78, locked, L"reader");
            require(await(Result::Type::Opened)->info.strokes.size() == 1, "encrypted save keeps password and ink");
            engine.close(78);
            engine.open(79, restricted, L"reader");
            require(!await(Result::Type::Opened)->info.printAllowed, "respect print restriction");
            engine.print(79, {}, {0, 0, 0, true, capture});
            await(Result::Type::OutputError);
            require(calls == 3, "restricted document did not reach print sink");
            engine.close(79);
            std::cout << "PASS: passwords, permissions, markup, clean export, print range and pixels\n";
            engine.open(1, source);
            auto opened = await(Result::Type::Opened);
            require(opened->info.pages.size() == 1 && opened->info.chapters.empty(), "open without outline");
            std::vector<Stroke> strokes = {
                {1, 0, Kind::Ink, {21, 101, 192, 255}, 2, {{20, 40, .7}, {60, 60, 3.6}, {90, 50, 1}}},
                {2, 0, Kind::Marker, {255, 235, 59, 72}, 12, {{20, 100, 12}, {90, 100, 12}}},
                {3, 0, Kind::Rectangle, {211, 47, 47, 255}, 2, {{110, 40, 2}, {170, 90, 2}}},
                {4, 0, Kind::Ellipse, {21, 101, 192, 255}, 2, {{190, 40, 2}, {250, 90, 2}}}};
            engine.save(1, strokes, "first", saved);
            std::cout << "Stage: initial save\n" << std::flush;
            require(await(Result::Type::Saved)->saveFingerprint == "first", "save point");
            engine.close(1);
            engine.open(2, saved);
            auto roundtrip = await(Result::Type::Opened);
            require(roundtrip->info.strokes.size() == strokes.size(), "stroke count preserved");
            for (size_t i = 0; i < strokes.size(); ++i)
                require(encode(strokes[i]) == encode(roundtrip->info.strokes[i]),
                        "stroke geometry preserved");
            engine.render(2, 0, 1);
            auto bitmap = await(Result::Type::Rendered);
            require(bitmap->bitmap.width == 300 && bitmap->bitmap.height == 400, "render size");
            // Rendering mirror must suppress own saved ink, which the UI overlays.
            size_t notWhite = 0;
            for (size_t i = 0; i < bitmap->bitmap.pixels.size(); i += 4)
                if (bitmap->bitmap.pixels[i] != 255 || bitmap->bitmap.pixels[i + 1] != 255 ||
                    bitmap->bitmap.pixels[i + 2] != 255)
                    ++notWhite;
            require(notWhite == 0, "saved ink must not be drawn twice by UI");
            engine.render(2, 0, 2, true);
            auto visible = await(Result::Type::Rendered);
            size_t blue = 0, yellow = 0, red = 0;
            const auto &pixels = visible->bitmap.pixels;
            for (size_t k = 0; k < pixels.size(); k += 4) {
                if (pixels[k] > 120 && pixels[k + 2] < 100)
                    ++blue;
                if (pixels[k] < 245 && pixels[k + 1] > 240 && pixels[k + 2] > 240)
                    ++yellow;
                if (pixels[k + 2] > 150 && pixels[k] < 100)
                    ++red;
            }
            require(blue > 150 && red > 100 && yellow > 100,
                    "saved vector appearances must actually render in PDFium");
            translate(strokes[0], 15, 7);
            strokes.erase(strokes.begin() + 1);
            engine.save(2, strokes, "second");
            std::cout << "Stage: overwrite after move/delete\n" << std::flush;
            await(Result::Type::Saved);
            engine.close(2);
            engine.open(3, saved);
            auto edited = await(Result::Type::Opened);
            require(edited->info.strokes.size() == 3, "delete persisted");
            require(encode(edited->info.strokes[0]) == encode(strokes[0]),
                    "move persisted without pressure replay");
            engine.close(1);
            engine.close(2);
            engine.close(3);
            engine.open(4, book);
            auto large = await(Result::Type::Opened);
            require(large->info.pages.size() == 120, "120-page document metadata");
            auto last = strokes.front();
            last.page = 119;
            engine.save(4, {last}, "last-page", bookSaved);
            await(Result::Type::Saved);
            engine.close(4);
            engine.open(5, bookSaved);
            auto finalPage = await(Result::Type::Opened);
            require(finalPage->info.strokes.size() == 1 && finalPage->info.strokes[0].page == 119,
                    "last page annotation survived");
            engine.render(5, 119, 1, true);
            auto rotated = await(Result::Type::Rendered);
            size_t inkPixels = 0;
            for (size_t i = 0; i < rotated->bitmap.pixels.size(); i += 4)
                if (rotated->bitmap.pixels[i] > 120 && rotated->bitmap.pixels[i + 2] < 100)
                    ++inkPixels;
            require(inkPixels > 20, "rotated page annotation appearance");
            // Rapid page/zoom changes must converge to the newest request, even when
            // older rendering is already running or has just delivered a callback.
            for (uint64_t ticket = 1; ticket <= 100; ++ticket)
                engine.render(5, int(ticket % 120), ticket % 2 ? 4.0 : .5, false, ticket);
            engine.cancelRender(5);
            engine.render(5, 119, 1.25, true, 101);
            bool newest = false;
            for (int n = 0; n < 101 && !newest; ++n) {
                auto rendered = await(Result::Type::Rendered);
                if (rendered->renderTicket == 101) {
                    newest = true;
                    require(rendered->bitmap.page == 119 && rendered->bitmap.scale == 1.25,
                            "newest page/zoom render must win");
                }
            }
            require(newest, "latest render completion");
            engine.close(5);
            engine.open(6, textSource);
            await(Result::Type::Opened);
            auto started = std::chrono::steady_clock::now();
            size_t totalMatches = 0;
            for (int page = 0; page < 120; ++page) {
                engine.text(6, page, uint64_t(page + 1), L"wrapped world");
                auto text = await(Result::Type::Text);
                require(text->error.empty() && text->text && text->text->copyAllowed,
                        "read actual PDF text on background worker");
                require(text->textTicket == uint64_t(page + 1) && text->textPage == page,
                        "text request identity survives asynchronous delivery");
                if (text->matches.size() != 1 || text->matches.front().boxes.size() != 2) {
                    std::cout << "Text diagnostic: matches=" << text->matches.size() << '\n';
                    for (const auto &c : text->text->characters)
                        std::cout << unsigned(c.unicode) << " [" << c.box.l << ',' << c.box.t << ','
                                  << c.box.r << ',' << c.box.b << "] visible=" << c.visible << '\n';
                }
                require(text->matches.size() == 1 && text->matches.front().boxes.size() == 2,
                        "PDFium generated line breaks must be searchable");
                auto &m = text->matches.front();
                require(selectedText(*text->text, m.first, m.last) == L"wrapped\r\nworld",
                        "PDF selection preserves its source text");
                require(findText(*text->text, L"world Next").empty(), "real PDF paragraph gap");
                totalMatches += text->matches.size();
            }
            std::cout << "Text: 120 pages, " << totalMatches << " matches in "
                      << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count()
                      << " ms (sequential background extraction/search)\n";
            engine.open(7, rotatedTextSource);
            auto rotatedInfo = await(Result::Type::Opened);
            engine.text(7, 0, 500, L"Hello");
            auto rotatedText = await(Result::Type::Text);
            require(rotatedText->text && rotatedText->matches.size() == 1, "rotated PDF text extraction");
            if (findText(*rotatedText->text, L"wrapped world").size() != 1 ||
                !findText(*rotatedText->text, L"world Next").empty()) {
                std::cout << "Rotated text diagnostic:\n";
                for (const auto &c : rotatedText->text->characters)
                    std::cout << unsigned(c.unicode) << " paragraph=" << c.paragraphBefore << '\n';
            }
            require(findText(*rotatedText->text, L"wrapped world").size() == 1 &&
                        findText(*rotatedText->text, L"world Next").empty(),
                    "paragraph inference is independent of display rotation");
            const auto &box = rotatedText->text->characters.front().box;
            require(box.l > 300 && box.l < 380 && box.t >= 19 && box.t < 30 &&
                        box.r < rotatedInfo->info.pages[0].w && box.b < rotatedInfo->info.pages[0].h,
                    "rotated glyph boxes use displayed page coordinates");
            require(rotatedText->text->hit({(box.l + box.r) / 2, (box.t + box.b) / 2}, 0) == 0,
                    "rotated glyph hit test agrees with PDFium page mapping");
            engine.render(7, 0, 1);
            auto afterText = await(Result::Type::Rendered);
            require(afterText->bitmap.width == 400 && afterText->bitmap.height == 300,
                    "text parsing restores the page rotation before rendering");
            auto lines = textBoxes(*rotatedText->text, 0, 4);
            require(lines.size() == 1, "rotated word groups by natural baseline");
            auto line = textMarkup(456, *rotatedText->text, lines[0], Kind::Underline, {0,0,255,255});
            auto ink = markupFill(line);
            require(ink.r - ink.l < 2 && ink.b - ink.t > 13 && ink.l == lines[0].l,
                    "rotated underline follows baseline");
            engine.save(7, {line}, "vertical");
            await(Result::Type::Saved);
            engine.open(7, rotatedTextSource);
            auto reread = await(Result::Type::Opened);
            require(reread->info.strokes.size() == 1 && encode(reread->info.strokes[0]) == encode(line),
                    "rotated underline survives PDF save and reopen");
            engine.close(6);
            engine.close(7);
        }
        // Only delete the explicitly generated files, no recursive filesystem removal.
        for (auto name : {"navigation.pdf", "clean.pdf", "locked.pdf", "no-print.pdf"})
            std::filesystem::remove(dir / name);
        std::filesystem::remove(source);
        std::filesystem::remove(saved);
        std::filesystem::remove(book);
        std::filesystem::remove(bookSaved);
        std::filesystem::remove(textSource);
        std::filesystem::remove(rotatedTextSource);
        std::filesystem::remove(dir);
        std::cout << "PASS: real PDF open/render/save/reopen, Ink/Marker/Square/Circle, move/delete\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
