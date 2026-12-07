// String helpers shared by every component. UTF-8 everywhere internally;
// convert at the Win32 boundary.
#pragma once
#include <string>

std::string Utf8(const std::wstring& w);
std::string Utf8(const wchar_t* w, size_t len);
std::wstring Wide(const std::string& utf8);
std::string ToUpper(std::string s);
bool EqualsI(const std::string& a, const std::string& b);
bool EndsWithI(const std::string& s, const std::string& suffix);
