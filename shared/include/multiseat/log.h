// Tiny thread-safe logger: timestamped lines to a file and optionally stdout.
#pragma once
#include <string>

namespace multiseat {

void LogOpen(const std::string& path, bool echoToStdout);
void Log(const char* fmt, ...);

} // namespace multiseat
