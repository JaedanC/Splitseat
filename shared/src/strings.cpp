#include <multiseat/strings.h>

#include <windows.h>
#include <algorithm>
#include <cctype>

std::string Utf8(const wchar_t* w, size_t len)
{
    if (!w || len == 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, (int)len, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, (int)len, s.data(), n, nullptr, nullptr);
    return s;
}

std::string Utf8(const std::wstring& w) { return Utf8(w.c_str(), w.size()); }

std::wstring Wide(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string ToUpper(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)toupper(c); });
    return s;
}

bool EqualsI(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && _stricmp(a.c_str(), b.c_str()) == 0;
}

bool EndsWithI(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && _stricmp(s.c_str() + s.size() - suffix.size(), suffix.c_str()) == 0;
}
