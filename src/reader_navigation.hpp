#pragma once
#include "pdf_engine.hpp"
#include "storage.hpp"

namespace pb {
// Extra reader rotation never changes stored page coordinates or the PDF.
inline Size turnedSize(Size size, int rotation) {
    return rotation % 2 ? Size{size.h, size.w} : size;
}
inline Point turnedPoint(Point p, Size size, int rotation) {
    switch (rotation) {
    case 1: return {size.h - p.y, p.x, p.width};
    case 2: return {size.w - p.x, size.h - p.y, p.width};
    case 3: return {p.y, size.w - p.x, p.width};
    default: return p;
    }
}
inline Point originalPoint(Point p, Size size, int rotation) {
    return turnedPoint(p, turnedSize(size, rotation), (4 - rotation) % 4);
}
inline Bounds turnedBox(Bounds b, Size size, int rotation) {
    auto a = turnedPoint({b.l, b.t}, size, rotation), z = turnedPoint({b.r, b.b}, size, rotation);
    return {std::min(a.x,z.x), std::min(a.y,z.y), std::max(a.x,z.x), std::max(a.y,z.y)};
}
struct ReadingPosition {
    int page{}, rotation{};
    double scale{}, offset{}, horizontal{};
    bool fit{}, whole{}, spread{};
};
enum class ReaderTab { Outline, Bookmarks, Thumbnails, Notes };

struct ReaderNavigation {
    bool open{}, limited{};
    ReaderTab tab{};
    std::vector<Chapter> chapters;
    std::vector<int> visible;
    std::vector<Bookmark> marks;
    std::array<double, 4> offsets{};
    std::vector<ReadingPosition> back, forward;
    std::vector<ReviewNote> external;
    struct NoteRow { int page; int stroke, foreign; };
    std::vector<NoteRow> notes;
    uint64_t listedRevision{UINT64_MAX};
    void listNotes(const History &history) {
        if (listedRevision == history.revision) return;
        listedRevision = history.revision;
        notes.clear();
        const auto &strokes = history.current();
        for (int i = 0; i < int(strokes.size()); ++i)
            notes.push_back({strokes[i].page, i, -1});
        for (int i = 0; i < int(external.size()); ++i)
            notes.push_back({external[i].page, -1, i});
        std::stable_sort(notes.begin(), notes.end(), [](auto a, auto b) { return a.page < b.page; });
    }
    static constexpr int thumbnailLimit = 24;
    int followedPage{-1};
    uint64_t thumbnailTicket{}, linkTicket{};
    int pendingThumbnail{-1};

    bool hasChildren(int i) const {
        return i + 1 < int(chapters.size()) && chapters[i + 1].depth > chapters[i].depth;
    }
    void rebuild() {
        visible.clear();
        int depth = 0;
        for (int i = 0; i < int(chapters.size()); ++i) {
            const auto &c = chapters[i];
            if (c.depth <= depth) {
                visible.push_back(i);
                depth = c.depth + int(c.expanded);
            }
        }
    }
    double &offset() { return offsets[size_t(tab)]; }
    double rowHeight() const { return tab == ReaderTab::Thumbnails ? 182 : 38; }
    int count(int pages) const {
        if (tab == ReaderTab::Thumbnails) return pages;
        if (tab == ReaderTab::Bookmarks) return int(marks.size());
        if (tab == ReaderTab::Notes) return int(notes.size());
        return int(visible.size());
    }
    void arrange(int page, int pages, double viewport) {
        const double h = rowHeight();
        if (tab == ReaderTab::Thumbnails && followedPage != page) {
            followedPage = page;
            if (page * h < offset() || (page + 1) * h > offset() + viewport)
                offset() = (page + .5) * h - viewport / 2;
        }
        offset() = std::clamp(offset(), 0., std::max(0., h * count(pages) - viewport));
    }
};

struct DocumentRail {
    double left{}, top{}, bottom{}, range{}, thumb{}, travel{}, position{};
    DocumentRail(double width, double start, double end, double viewport, double maximum, double scroll)
        : left(width - 18), top(start), bottom(end), range(maximum) {
        const double length = std::max(0., end - start);
        thumb = std::min(length, std::max(34., length * viewport / std::max(1., viewport + range)));
        travel = length - thumb;
        position = top + (range > 0 ? scroll / range * travel : 0);
    }
    bool enabled() const { return range > 0 && travel > 0; }
    bool contains(double x, double y) const {
        // Keep the native six-DIP window resize margin free.
        return enabled() && x >= left && x <= left + 12 && y >= top && y <= bottom;
    }
    double scrollAt(double y, double grab) const {
        return enabled() ? std::clamp((y - grab - top) / travel, 0., 1.) * range : 0;
    }
};
} // namespace pb
