#pragma once
//
// The logging interface, and a console implementation for use outside X-Plane.
// The one the plugin uses, writing to Log.txt, is in xplane_hooks.h.

#include <stdarg.h>
#include <stdio.h>

#include <string>

namespace zoal {

// Mirrors pkg.Logger (pkg/logger.go). The *f methods are printf-style:
// C++ call sites format with printf verbs (%s, %d, %.1f), not Go verbs
// (%v), so they never share format strings with the Go side.
class Logger {
public:
    virtual ~Logger() = default;

    virtual void Infof(const char* format, ...) = 0;
    virtual void Info(const std::string& message) = 0;
    virtual void Debugf(const char* format, ...) = 0;
    virtual void Debug(const std::string& message) = 0;
    virtual void Errorf(const char* format, ...) = 0;
    virtual void Error(const std::string& message) = 0;
    virtual void Warningf(const char* format, ...) = 0;
    virtual void Warning(const std::string& message) = 0;
};

// Mirrors pkg/honeycomb/logger.go's ConsoleLogger: prints to stdout, one
// line per message, "Prefix: message" via fmt.Println's operand spacing.
class ConsoleLogger : public Logger {
public:
    void Infof(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        emit("Info: ", format, ap);
        va_end(ap);
    }
    void Info(const std::string& message) override { emitPlain("Info: ", message); }

    void Debugf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        emit("Debug: ", format, ap);
        va_end(ap);
    }
    // Go's ConsoleLogger.Debug prints without a prefix (pkg/honeycomb/logger.go).
    void Debug(const std::string& message) override { emitPlain("", message); }

    void Errorf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        emit("Error: ", format, ap);
        va_end(ap);
    }
    // Go's ConsoleLogger.Error prints without a prefix (pkg/honeycomb/logger.go).
    void Error(const std::string& message) override { emitPlain("", message); }

    void Warningf(const char* format, ...) override {
        va_list ap;
        va_start(ap, format);
        emit("Warning: ", format, ap);
        va_end(ap);
    }
    void Warning(const std::string& message) override { emitPlain("Warning: ", message); }

private:
    static void emit(const char* prefix, const char* format, va_list ap) {
        // Two-pass vsnprintf so long messages are never truncated.
        va_list ap_copy;
        va_copy(ap_copy, ap);
        int n = vsnprintf(nullptr, 0, format, ap_copy);
        va_end(ap_copy);
        if (n < 0) {
            printf("%s<vsnprintf error>\n", prefix);
            return;
        }
        std::string formatted(static_cast<size_t>(n) + 1, '\0');
        vsnprintf(&formatted[0], static_cast<size_t>(n) + 1, format, ap);
        printf("%s%s\n", prefix, formatted.c_str());
    }

    static void emitPlain(const char* prefix, const std::string& message) {
        printf("%s%s\n", prefix, message.c_str());
    }
};

}  // namespace zoal
