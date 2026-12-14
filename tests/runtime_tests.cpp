#include "runtime_trace.hpp"
#include <fstream>
#include <iostream>
#include <thread>
#include <windows.h>
int main() {
    using namespace pb;
    const auto directory =
        std::filesystem::current_path() / ("runtime-test-" + std::to_string(GetCurrentProcessId()));
    try {
        {
            RuntimeMonitor monitor(directory, std::chrono::milliseconds(100));
            {
                RuntimeStage ui(RuntimeThread::Ui, "ui.test-stall");
                RuntimeStage pdf(RuntimeThread::Pdf, "pdf.test-render");
                RuntimeStage storage(RuntimeThread::Storage, "storage.test-write");
                runtimeEvent(RuntimeThread::Ui, "test.lifecycle", -1600, 144);
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
            }
            for (int i = 0; i < 8; ++i) {
                runtimeHeartbeat(0x113);
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        }
        bool detected = false;
        for (auto &entry : std::filesystem::directory_iterator(directory)) {
            std::ifstream input(entry.path());
            const std::string log{std::istreambuf_iterator<char>(input), {}};
            detected = detected || (log.find("UI=STALLED") != std::string::npos &&
                       log.find("ui.test-stall") != std::string::npos &&
                       log.find("pdf.test-render") != std::string::npos &&
                       log.find("UI=responsive") != std::string::npos &&
                       log.find("STOP") != std::string::npos &&
                       log.find("storage.test-write") != std::string::npos &&
                       log.find("event=test.lifecycle a=-1600 b=144") != std::string::npos);
            input.close();
            std::filesystem::remove(entry.path());
        }
        std::filesystem::remove(directory);
        if (!detected)
            throw std::runtime_error("watchdog did not record stalled stages and recovery");
        {
            RuntimeMonitor monitor(directory, std::chrono::milliseconds(40), 1024);
            for (int round = 0; round < 8; ++round) {
                for (int i = 0; i < 1200; ++i) runtimeEvent(RuntimeThread::Ui, "test.rotation", i, round);
                runtimeHeartbeat(0);
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        }
        size_t logs = 0;
        bool dropped = false, rotated = false;
        for (auto &entry : std::filesystem::directory_iterator(directory)) {
            if (entry.path().extension() == ".log") {
                ++logs;
                if (std::filesystem::file_size(entry.path()) > 1400) throw std::runtime_error("unbounded log file");
                rotated = rotated || entry.path().filename().string().find("runtime-ring-") == 0;
                std::ifstream input(entry.path());
                const std::string log{std::istreambuf_iterator<char>(input), {}};
                dropped = dropped || log.find("EVENTS_DROPPED") != std::string::npos;
            }
            std::filesystem::remove(entry.path());
        }
        std::filesystem::remove(directory);
        if (logs > 4 || !rotated || !dropped) throw std::runtime_error("bounded ring/overflow diagnostics failed");
        std::cout << "PASS: background watchdog records blocked UI and recovery\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
