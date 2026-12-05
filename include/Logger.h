#pragma once

#include <format>
#include <string>
#include <string_view>

//============= Logging =============
namespace logger
{
    void Initialize(std::string_view name);
    void Write(const char* level, std::string_view message);

    template <class... Args>
    void info(std::format_string<Args...> fmt, Args&&... args) {
        Write("info", std::format(fmt, std::forward<Args>(args)...));
    }

    template <class... Args>
    void warn(std::format_string<Args...> fmt, Args&&... args) {
        Write("warn", std::format(fmt, std::forward<Args>(args)...));
    }

    template <class... Args>
    void error(std::format_string<Args...> fmt, Args&&... args) {
        Write("error", std::format(fmt, std::forward<Args>(args)...));
    }

    template <class... Args>
    void critical(std::format_string<Args...> fmt, Args&&... args) {
        Write("critical", std::format(fmt, std::forward<Args>(args)...));
    }
}

#define VF_VLOG(...)                     \
    do {                                 \
        if (Slots::g_verboseLog) {       \
            logger::info(__VA_ARGS__);   \
        }                                \
    } while (0)
