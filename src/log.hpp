// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "companion.h"

namespace companion_log
{

enum class LogLevel { Debug = COMPANION_LOG_DEBUG, Info = COMPANION_LOG_INFO, Warn = COMPANION_LOG_WARN, Error = COMPANION_LOG_ERROR };

// printf-style; goes to the callback set with companion_set_log, else stderr.
void Log(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

}
