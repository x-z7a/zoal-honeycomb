#pragma once
//
// Shared test helper for the plain-assert C++ test binaries (make test):
// a Logger that records every message so tests can assert on exact log text.
//
// The *f methods format with printf verbs (Go's %v and friends have no C++
// equivalent); the recorded string is the formatted result.
//
// Thread-safe: producer threads (e.g. HidManager's send loop) may append while
// the test thread reads. Read through snapshot(), which copies the recorded
// messages under the lock — touching a growing vector concurrently is a data
// race (ThreadSanitizer flags it).
//
// Only *_test.cpp files include this header, so it never links into anything
// else — but note that make test compiles every non-test src/*.cpp into every
// test binary, so keep test-only helpers in headers like this one, not in
// .cpp files.

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "logger.h"

namespace zoal_test {

class CapturingLogger : public zoal::Logger {
public:
    void Infof(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        record(format, ap);
        va_end(ap);
    }
    void Info(const std::string& message) override { append(message); }

    void Debugf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        record(format, ap);
        va_end(ap);
    }
    void Debug(const std::string& message) override { append(message); }

    void Errorf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        record(format, ap);
        va_end(ap);
    }
    void Error(const std::string& message) override { append(message); }

    void Warningf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        record(format, ap);
        va_end(ap);
    }
    void Warning(const std::string& message) override { append(message); }

    // Copy of the recorded messages, taken under the lock. Use this whenever
    // a producer thread may still be appending.
    std::vector<std::string> snapshot() const {
        std::lock_guard<std::mutex> lock(mu_);
        return messages_;
    }

private:
    void record(const char* format, va_list ap) {
        char buf[256];
        vsnprintf(buf, sizeof(buf), format, ap);
        append(std::string(buf));
    }

    void append(const std::string& message) {
        std::lock_guard<std::mutex> lock(mu_);
        messages_.push_back(message);
    }

    mutable std::mutex mu_;
    std::vector<std::string> messages_;
};

}  // namespace zoal_test