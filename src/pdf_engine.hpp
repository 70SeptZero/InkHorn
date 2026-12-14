#pragma once
#include "core.hpp"
#include "pdf_text.hpp"
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <string_view>

namespace pb {
struct Destination {
    int page{-1};
    double x{}, y{}; // Unscaled top-left page coordinates, like ink and text.
};
struct Chapter {
    std::wstring title;
    int depth{};
    Destination target;
    bool expanded{};
};
bool webLinkAllowed(const std::wstring &url);
struct ReviewNote {
    int page{};
    Bounds box;
    std::wstring label;
};
struct PrintRequest {
    int first{}, last{}, rotation{};
    bool annotations{true};
    // The PDF worker sends one bounded BGRA page at a time to the spooler.
    std::function<void(int, Size, const struct Bitmap &)> output;
};
struct DocumentInfo {
    uint64_t id{};
    std::filesystem::path path;
    std::vector<Size> pages;
    std::vector<Chapter> chapters;
    bool outlineLimited{};
    bool printAllowed{};
    std::vector<ReviewNote> notes;
    std::vector<Stroke> strokes;
    int64_t sourceStamp{};
    uintmax_t sourceSize{};
};
struct Bitmap {
    uint64_t document{};
    int page{}, width{}, height{};
    double scale{};
    std::vector<uint8_t> pixels;
};
struct Result {
    enum class Type { Opened, Rendered, Saved, Text, Thumbnail, Link, Password, Exported, Printed, OutputError, Failed } type{Type::Failed};
    uint64_t document{};
    DocumentInfo info;
    Bitmap bitmap;
    std::string saveFingerprint;
    std::filesystem::path path;
    int64_t sourceStamp{};
    uintmax_t sourceSize{};
    std::wstring error;
    uint64_t renderTicket{};
    uint64_t navigationTicket{};
    Destination destination;
    std::wstring url;
    uint64_t textTicket{};
    int textPage{-1};
    std::shared_ptr<PageText> text;
    std::vector<TextMatch> matches;
};
class PdfEngine {
  public:
    using Callback = std::function<void(std::shared_ptr<Result>)>;
    explicit PdfEngine(Callback);
    ~PdfEngine();
    void open(uint64_t, const std::filesystem::path &, std::wstring_view password = {});
    void exportClean(uint64_t, const std::filesystem::path &);
    void print(uint64_t, std::vector<Stroke>, PrintRequest);
    void render(uint64_t, int, double, bool includeSavedAnnotations = false, uint64_t ticket = 0);
    void cancelRender(uint64_t);
    void thumbnail(uint64_t, int page, uint64_t ticket);
    void cancelThumbnail(uint64_t);
    void link(uint64_t, int page, Point, uint64_t ticket);
    void text(uint64_t, int page, uint64_t ticket, const std::wstring &query = {});
    void cancelText(uint64_t);
    void save(uint64_t, std::vector<Stroke>, std::string, const std::filesystem::path &target = {});
    void close(uint64_t);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace pb
