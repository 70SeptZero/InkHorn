#pragma once
#include <chrono>
#include <filesystem>
#include <memory>
#include <cstdint>

namespace pb {
// Stage names must have static storage; no document text or paths are recorded.
enum class RuntimeThread { Ui, Pdf, Storage };
// Static names only. Lock-free, bounded queue; file I/O runs on the monitor thread.
void runtimeEvent(RuntimeThread thread, const char *name, int64_t a = 0, int64_t b = 0);
void runtimeHeartbeat(unsigned message);
class RuntimeStage {
    RuntimeThread thread_;
    const char *previous_;
    unsigned long long since_;
    unsigned long long started_;
    const char *name_;

  public:
    RuntimeStage(RuntimeThread thread, const char *name);
    ~RuntimeStage();
};
class RuntimeMonitor {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit RuntimeMonitor(const std::filesystem::path &directory,
                            std::chrono::milliseconds threshold = std::chrono::seconds(1),
                            size_t logBytes = 1024 * 1024);
    ~RuntimeMonitor();
};
} // namespace pb
