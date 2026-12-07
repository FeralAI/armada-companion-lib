// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdarg>
#include <cstdio>
#include <mutex>

#include "log.hpp"

namespace
{
std::mutex logMutex;
companion_log_fn logFn = nullptr;
void* logUser = nullptr;
}

extern "C" void companion_set_log(companion_log_fn fn, void* user)
{
    std::lock_guard lock(logMutex);
    logFn = fn;
    logUser = user;
}

void companion_log::Log(LogLevel level, const char* fmt, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    std::lock_guard lock(logMutex);
    if (logFn)
        logFn(static_cast<int>(level), buf, logUser);
    else
        fputs(buf, stderr);
}
