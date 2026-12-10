#include "seat_credentials.h"

#include <windows.h>
#include <ntsecapi.h>

#include <multiseat/strings.h>

#include <string>

namespace seatcred {

namespace {

// Named by seat index + 1 (from when the Desktop was "seat 1"): kept so stored passwords stay valid.
std::wstring KeyName(int seat) { return L"L$MultiseatSeat" + std::to_wstring(seat + 1); }

LSA_UNICODE_STRING Lsa(const std::wstring& s)
{
    LSA_UNICODE_STRING u;
    u.Buffer = const_cast<PWSTR>(s.c_str());
    u.Length = (USHORT)(s.size() * sizeof(wchar_t));
    u.MaximumLength = u.Length;
    return u;
}

LSA_HANDLE OpenPolicy(ACCESS_MASK access)
{
    LSA_OBJECT_ATTRIBUTES oa{};
    LSA_HANDLE h = nullptr;
    return LsaOpenPolicy(nullptr, &oa, access, &h) == 0 ? h : nullptr;
}

} // namespace

void Wipe(std::wstring& s)
{
    if (!s.empty()) SecureZeroMemory(&s[0], s.size() * sizeof(wchar_t));
    s.clear();
}

bool SameAccount(const std::wstring& a, const std::wstring& b)
{
    auto user = [](const std::wstring& s) { const size_t k = s.find_last_of(L'\\'); return k == std::wstring::npos ? s : s.substr(k + 1); };
    return _wcsicmp(user(a).c_str(), user(b).c_str()) == 0;
}

bool Store(int seat, const std::wstring& account, const std::wstring& plain, std::string* error)
{
    std::wstring password = plain.empty() ? std::wstring() : L"MSV2\n" + account + L"\n" + plain;
    LSA_HANDLE policy = OpenPolicy(POLICY_CREATE_SECRET);
    if (!policy) { if (error) *error = "cannot open the LSA policy (the service runs as SYSTEM)"; return false; }
    const std::wstring key = KeyName(seat);
    LSA_UNICODE_STRING k = Lsa(key);
    LSA_UNICODE_STRING v = Lsa(password);
    const NTSTATUS st = LsaStorePrivateData(policy, &k, password.empty() ? nullptr : &v);
    LsaClose(policy);
    Wipe(password);
    if (st != 0 && !(plain.empty() && st == (NTSTATUS)0xC0000034 /*STATUS_OBJECT_NAME_NOT_FOUND*/)) {
        if (error) *error = "storing the secret failed (error " + std::to_string(LsaNtStatusToWinError(st)) + ")";
        return false;
    }
    return true;
}

bool Load(int seat, std::wstring& password, std::wstring* account)
{
    password.clear();
    if (account) account->clear();
    LSA_HANDLE policy = OpenPolicy(POLICY_GET_PRIVATE_INFORMATION);
    if (!policy) return false;
    const std::wstring key = KeyName(seat);
    LSA_UNICODE_STRING k = Lsa(key);
    PLSA_UNICODE_STRING v = nullptr;
    const NTSTATUS st = LsaRetrievePrivateData(policy, &k, &v);
    LsaClose(policy);
    if (st != 0 || !v) return false;
    password.assign(v->Buffer, v->Length / sizeof(wchar_t));
    SecureZeroMemory(v->Buffer, v->Length);
    LsaFreeMemory(v);
    if (password.rfind(L"MSV2\n", 0) == 0) {
        const size_t nl = password.find(L'\n', 5);
        if (nl == std::wstring::npos) { Wipe(password); return false; }
        if (account) *account = password.substr(5, nl - 5);
        std::wstring rest = password.substr(nl + 1);
        Wipe(password);
        password = std::move(rest);
    }
    return !password.empty();
}

bool HasFor(int seat, const std::string& account)
{
    std::wstring p, a;
    const bool ok = Load(seat, p, &a);
    Wipe(p);
    if (!ok) return false;
    if (a.empty()) return true;
    return SameAccount(a, Wide(account));
}

bool Has(int seat)
{
    std::wstring p;
    const bool ok = Load(seat, p);
    Wipe(p);
    return ok;
}

} // namespace seatcred
