#pragma once
#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include "spsc_queue.hpp"
#include "types.hpp"

namespace cpeed {

inline constexpr char kJournalMagic[8] = {'C', 'P', 'D', 'J', 'N', 'L', '0', '1'};

// Append-only input log. The hot path only pushes to a queue; a background
// thread does the file I/O. Native endianness: replay on the same architecture.
class JournalWriter {
public:
    explicit JournalWriter(const std::string& path) : file_(std::fopen(path.c_str(), "wb")) {
        if (!file_) throw std::runtime_error("cannot open journal " + path);
        std::fwrite(kJournalMagic, 1, sizeof kJournalMagic, file_);
        thread_ = std::thread([this] { run(); });
    }
    ~JournalWriter() { close(); }
    JournalWriter(const JournalWriter&) = delete;
    JournalWriter& operator=(const JournalWriter&) = delete;

    // Never drops: a journal with holes cannot be replayed.
    void append(const InputEvent& e) {
        while (!queue_.try_push(e)) std::this_thread::yield();
    }

    // Returns false if any write failed.
    bool close() {
        if (file_) {
            done_.store(true, std::memory_order_release);
            thread_.join();
            if (std::fclose(file_) != 0) failed_ = true;
            file_ = nullptr;
        }
        return !failed_;
    }

private:
    void run() {
        InputEvent e;
        for (;;) {
            if (queue_.try_pop(e)) {
                if (std::fwrite(&e, sizeof e, 1, file_) != 1) failed_ = true;
            } else if (done_.load(std::memory_order_acquire)) {
                while (queue_.try_pop(e))
                    if (std::fwrite(&e, sizeof e, 1, file_) != 1) failed_ = true;
                return;
            } else {
                std::this_thread::yield();
            }
        }
    }

    SpscQueue<InputEvent, 1 << 14> queue_;
    std::FILE* file_;
    std::thread thread_;
    std::atomic<bool> done_{false};
    bool failed_{false};
};

template <class Sink>
std::size_t replay_journal(const std::string& path, Sink&& sink) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) throw std::runtime_error("cannot open journal " + path);
    char magic[sizeof kJournalMagic];
    if (std::fread(magic, 1, sizeof magic, f) != sizeof magic ||
        std::memcmp(magic, kJournalMagic, sizeof magic) != 0) {
        std::fclose(f);
        throw std::runtime_error("not a cpeed journal: " + path);
    }
    InputEvent e;
    std::size_t n = 0;
    while (std::fread(&e, sizeof e, 1, f) == 1) {
        sink(e);
        ++n;
    }
    std::fclose(f);
    return n;
}

}  // namespace cpeed
