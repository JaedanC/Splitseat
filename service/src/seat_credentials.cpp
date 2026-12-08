#include "seat_credentials.h"

#include <windows.h>
#include <ntsecapi.h>

#include <string>

namespace seatcred {

namespace {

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

bool Store(int seat, const std::wstring& password, std::string* error)
{
    LSA_HANDLE policy = OpenPolicy(POLICY_CREATE_SECRET);
    if (!policy) { if (error) *error = "cannot open the LSA policy (the service runs as SYSTEM)"; return false; }
    const std::wstring key = KeyName(seat);
    LSA_UNICODE_STRING k = Lsa(key);
    LSA_UNICODE_STRING v = Lsa(password);
    const NTSTATUS st = LsaStorePrivateData(policy, &k, password.empty() ? nullptr : &v);
    LsaClose(policy);
    if (st != 0 && !(password.empty() && st == (NTSTATUS)0xC0000034 /*STATUS_OBJECT_NAME_NOT_FOUND*/)) {
        if (error) *error = "storing the secret failed (error " + std::to_string(LsaNtStatusToWinError(st)) + ")";
        return false;
    }
    return true;
}

bool Load(int seat, std::wstring& password)
{
    password.clear();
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
    return !password.empty();
}

bool Has(int seat)
{
    std::wstring p;
    const bool ok = Load(seat, p);
    Wipe(p);
    return ok;
}

} // namespace seatcred
