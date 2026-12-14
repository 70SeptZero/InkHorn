#include "runtime_trace.hpp"
#include "display_diagnostics.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <windows.h>

namespace pb {
namespace {
struct StageState {
    std::atomic<const char *> name{"idle"};
    std::atomic<ULONGLONG> since{};
};
std::array<StageState, 3> stages;
struct Event {
    std::atomic<ULONGLONG> sequence{}, time{};
    std::atomic<const char *> name{};
    std::atomic<int64_t> a{}, b{};
};
// One single-producer ring per role, so logging never waits on another worker.
std::array<std::array<Event, 512>, 3> events;
std::array<std::atomic<ULONGLONG>, 3> eventCounts{};
std::atomic<ULONGLONG> heartbeat{};
std::atomic<unsigned> lastMessage{};
ULONGLONG elapsed(ULONGLONG now, ULONGLONG then) {
    // A heartbeat may be published just after the monitor reads its own clock.
    return now >= then ? now - then : 0;
}
} // namespace
void runtimeEvent(RuntimeThread thread, const char *name, int64_t a, int64_t b) {
    const size_t role = size_t(thread);
    const auto count = eventCounts[role].load(std::memory_order_relaxed);
    auto &e = events[role][count % events[role].size()];
    e.sequence.store(0);
    e.time.store(GetTickCount64());
    e.name.store(name);
    e.a.store(a); e.b.store(b);
    e.sequence.store(count + 1);
    eventCounts[role].store(count + 1);
}
void runtimeHeartbeat(unsigned message) {
    lastMessage.store(message, std::memory_order_relaxed);
    heartbeat.store(GetTickCount64(), std::memory_order_relaxed);
}
RuntimeStage::RuntimeStage(RuntimeThread thread, const char *name)
    : thread_(thread), started_(GetTickCount64()), name_(name) {
    auto &state = stages[size_t(thread_)];
    since_ = state.since.exchange(GetTickCount64());
    previous_ = state.name.exchange(name);
}
RuntimeStage::~RuntimeStage() {
    const auto duration = elapsed(GetTickCount64(), started_);
    if (duration >= 16) runtimeEvent(thread_, name_, int64_t(duration));
    auto &state = stages[size_t(thread_)];
    state.name.store(previous_);
    state.since.store(since_);
}
struct RuntimeMonitor::Impl {
    std::mutex mutex;
    std::condition_variable cv;
    bool stop{};
    std::thread worker;
    std::filesystem::path directory_;
    Impl(const std::filesystem::path &directory, std::chrono::milliseconds threshold, size_t logBytes) : directory_(directory) {
        std::filesystem::create_directories(directory);
        SYSTEMTIME now{};
        GetLocalTime(&now);
        wchar_t filename[96]{};
        swprintf_s(filename, L"runtime-%04u%02u%02u-%02u%02u%02u-%lu.log", now.wYear, now.wMonth, now.wDay,
                   now.wHour, now.wMinute, now.wSecond, GetCurrentProcessId());
        std::ofstream output(directory / filename, std::ios::binary);
        if (!output)
            throw std::runtime_error("Cannot create portable runtime diagnostics");
        output << "InkHorn runtime diagnostics v2; no PDF contents or paths\nSTART\n";
        output.flush();
        runtimeHeartbeat(0);
        worker = std::thread([this, threshold, logBytes = std::clamp(logBytes, size_t(1024), size_t(1024 * 1024)),
                             output = std::move(output)]() mutable {
            const auto started = GetTickCount64();
            // Collected off the UI thread, once per process. The runtime log remains
            // useful even if an environment query fails.
            std::ofstream environment(directory_ / ("display-environment-" + std::to_string(GetCurrentProcessId()) + ".txt"), std::ios::binary);
            if (environment) writeDisplayEnvironment(environment);
            std::array<ULONGLONG, 3> consumed{};
            unsigned rotation{};
            ULONGLONG droppedEvents{};
            auto rotate = [&] {
                if (output.tellp() < std::streampos(logBytes)) return;
                output.close();
                output.open(directory_ / ("runtime-ring-" + std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(rotation++ % 3) + ".log"), std::ios::binary | std::ios::trunc);
                if (droppedEvents) output << "EVENTS_DROPPED total=" << droppedEvents << '\n';
            };
            auto drain = [&] {
                for (size_t role = 0; role < events.size(); ++role) {
                    const auto end = eventCounts[role].load();
                    if (end - consumed[role] > events[role].size()) {
                        droppedEvents += end - consumed[role] - events[role].size();
                        output << "EVENTS_DROPPED role=" << role << " count=" << end - consumed[role] - events[role].size() << '\n';
                        consumed[role] = end - events[role].size();
                    }
                    for (; consumed[role] < end; ++consumed[role]) {
                        auto &e = events[role][consumed[role] % events[role].size()];
                        const auto seq = e.sequence.load();
                        const auto time = e.time.load();
                        const auto name = e.name.load();
                        const auto a = e.a.load(), b = e.b.load();
                        if (seq != consumed[role] + 1 || seq != e.sequence.load() || !name) continue;
                        rotate();
                        output << "t=" << time << " role=" << role << " event=" << name << " a=" << a << " b=" << b << '\n';
                    }
                }
                output.flush();
            };
            const auto interval =
                std::clamp(threshold / 4, std::chrono::milliseconds(10), std::chrono::milliseconds(250));
            bool uiStalled = false, pdfSlow = false, storageSlow = false;
            ULONGLONG lastReport{};
            while (true) {
                {
                    std::unique_lock lock(mutex);
                    if (cv.wait_for(lock, interval, [&] { return stop; })) {
                        drain();
                        break;
                    }
                }
                drain();
                const auto now = GetTickCount64();
                const auto beat = heartbeat.load();
                const auto pdfSince = stages[1].since.load();
                const auto storageSince = stages[2].since.load();
                const auto uiAge = elapsed(now, beat), pdfAge = pdfSince ? elapsed(now, pdfSince) : 0;
                const auto storageAge = storageSince ? elapsed(now, storageSince) : 0;
                const bool blocked = uiAge >= ULONGLONG(threshold.count());
                const bool slow = pdfSince && pdfAge >= ULONGLONG(threshold.count());
                const bool saving = storageSince && storageAge >= ULONGLONG(threshold.count());
                if (((blocked || slow || saving) && ((!uiStalled && !pdfSlow && !storageSlow) || now - lastReport >= 5000)) ||
                    (!blocked && uiStalled) || (!slow && pdfSlow) || (!saving && storageSlow)) {
                    rotate();
                    {
                        output << "t=" << now - started << "ms UI=" << (blocked ? "STALLED" : "responsive")
                               << " heartbeat_age=" << uiAge << "ms msg=" << lastMessage.load()
                               << " ui_stage=" << stages[0].name.load()
                               << " pdf_stage=" << stages[1].name.load() << " pdf_age=" << pdfAge << "ms\n";
                        output << " ui_stage_age=" << (stages[0].since.load() ? elapsed(now, stages[0].since.load()) : 0)
                               << " storage_stage=" << stages[2].name.load()
                               << " storage_age=" << storageAge << "ms\n";
                        output.flush();
                    }
                    lastReport = now;
                }
                uiStalled = blocked;
                pdfSlow = slow;
                storageSlow = saving;
            }
            output << "STOP\n";
        });
    }
    ~Impl() {
        {
            std::lock_guard lock(mutex);
            stop = true;
        }
        cv.notify_one();
        worker.join();
    }
};
RuntimeMonitor::RuntimeMonitor(const std::filesystem::path &directory, std::chrono::milliseconds threshold, size_t logBytes)
    : impl_(std::make_unique<Impl>(directory, threshold, logBytes)) {}
RuntimeMonitor::~RuntimeMonitor() = default;
} // namespace pb
