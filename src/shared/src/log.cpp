#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <windows.h>
#include <shlobj.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace multiseat {
namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;
bool g_echo = true;
}

void LogOpen(const std::string& path, bool echoToStdout)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_echo = echoToStdout;
    if (g_file) { fclose(g_file); g_file = nullptr; }
    const std::wstring w = Wide(path);
    const size_t slash = w.find_last_of(L"\\/");
    if (slash != std::wstring::npos) SHCreateDirectoryExW(nullptr, w.substr(0, slash).c_str(), nullptr);
    g_file = _wfsopen(w.c_str(), L"a", _SH_DENYWR);
}

void Log(const char* fmt, ...)
{
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[2200];
    snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u.%03u  %s\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond, t.wMilliseconds, msg);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_echo) { fputs(line, stdout); fflush(stdout); }
    if (g_file) { fputs(line, g_file); fflush(g_file); }
}

} // namespace multiseat
