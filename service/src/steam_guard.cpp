#include "steam_guard.h"

#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <algorithm>
#include <set>

using namespace multiseat;

namespace {

constexpr wchar_t kSteamEvent[] = L"Global\\Valve_SteamIPC_Class";
constexpr wchar_t kLinkName[] = L"\\BaseNamedObjects\\Valve_SteamIPC_Class"; // what Global\ resolves to
constexpr wchar_t kLinkTarget[] = L"\\??\\Valve_SteamIPC_Class";             // each sign-in's own DosDevices

struct NtString {
    USHORT Length, MaximumLength;
    PWSTR Buffer;
};
struct NtObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    NtString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
};
using NtCreateSymbolicLinkObjectFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, NtObjectAttributes*, NtString*);
// A Steam holds the event: STATUS_OBJECT_NAME_COLLISION, or STATUS_OBJECT_TYPE_MISMATCH (what
// creating a link over an existing event returns, VM-tested).
constexpr LONG kNameCollision = (LONG)0xC0000035;
constexpr LONG kTypeMismatch = (LONG)0xC0000024;
constexpr ULONG kObjCaseInsensitive = 0x40;
constexpr ACCESS_MASK kSymbolicLinkAllAccess = 0xF0001;

NtString MakeString(const wchar_t* s)
{
    const USHORT bytes = (USHORT)(wcslen(s) * sizeof(wchar_t));
    return NtString{ bytes, (USHORT)(bytes + sizeof(wchar_t)), const_cast<PWSTR>(s) };
}

// A temporary symbolic link object (gone when 'out' is closed). Returns the NTSTATUS.
LONG CreateLink(const wchar_t* path, const wchar_t* target, HANDLE* out)
{
    static const auto create = reinterpret_cast<NtCreateSymbolicLinkObjectFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateSymbolicLinkObject"));
    if (!create) return (LONG)0xC0000002; // STATUS_NOT_IMPLEMENTED
    // Anyone may follow the link (query); only SYSTEM and administrators may change it.
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;WD)", SDDL_REVISION_1, &sd, nullptr))
        return (LONG)0xC0000001;
    NtString name = MakeString(path), to = MakeString(target);
    NtObjectAttributes oa{ sizeof(oa), nullptr, &name, kObjCaseInsensitive, sd, nullptr };
    *out = nullptr;
    const LONG status = create(out, kSymbolicLinkAllAccess, &oa, &to);
    LocalFree(sd);
    return status;
}

// "\Sessions\0\DosDevices\<logon id>": a logon's own \?? directory.
std::wstring DosDevicesOf(const LUID& l)
{
    wchar_t b[96];
    swprintf_s(b, L"\\Sessions\\0\\DosDevices\\%08lx-%08lx", (unsigned long)l.HighPart, (unsigned long)l.LowPart);
    return b;
}

bool LogonIdOf(HANDLE token, LUID& out)
{
    TOKEN_STATISTICS st{};
    DWORD n = 0;
    if (!GetTokenInformation(token, TokenStatistics, &st, sizeof(st), &n)) return false;
    out = st.AuthenticationId;
    return true;
}

std::string AccountName(PSID sid)
{
    wchar_t name[256], domain[256];
    DWORD n = 256, d = 256;
    SID_NAME_USE use;
    if (LookupAccountSidW(nullptr, sid, name, &n, domain, &d, &use)) return Utf8(std::wstring(name));
    LPWSTR text = nullptr;
    std::string out = "?";
    if (ConvertSidToStringSidW(sid, &text)) { out = Utf8(std::wstring(text)); LocalFree(text); }
    return out;
}

std::vector<int32_t> SteamSessions()
{
    std::vector<int32_t> out;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{ sizeof(pe) };
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        DWORD session = 0;
        if (_wcsicmp(pe.szExeFile, L"steam.exe") == 0 && ProcessIdToSessionId(pe.th32ProcessID, &session)) out.push_back((int32_t)session);
    }
    CloseHandle(snap);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

} // namespace

SteamGuard::SteamGuard(std::function<void()> onChange) : onChange_(std::move(onChange))
{
    stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

SteamGuard::~SteamGuard()
{
    SetEnabled(false);
    if (stop_) CloseHandle(stop_);
}

void SteamGuard::SetEnabled(bool on)
{
    if (on == thread_.joinable()) return;
    if (on) {
        ResetEvent(stop_);
        thread_ = std::thread(&SteamGuard::Run, this);
    } else {
        SetEvent(stop_);
        thread_.join();
    }
}

void SteamGuard::Status(DriverReport& rep) const
{
    std::lock_guard<std::mutex> lock(mu_);
    rep.steamState = state_;
    rep.steamSessions = sessions_;
    rep.steamOwner = owner_;
    rep.steamError = error_;
}

void SteamGuard::Run()
{
    Log("Steam guard on: each seat may run its own Steam");
    nextSessionScan_ = 0;
    do Check();
    while (WaitForSingleObject(stop_, 500) == WAIT_TIMEOUT);
    Restore();
    {
        std::lock_guard<std::mutex> lock(mu_);
        state_ = DriverReport::SteamOff;
        sessions_.clear();
        owner_.clear();
        error_.clear();
    }
    if (onChange_) onChange_();
    Log("Steam guard off");
}

void SteamGuard::LinkElevatedHalves()
{
    PWTS_SESSION_INFOW info = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &info, &count)) return;
    std::set<std::wstring> live;
    for (DWORD i = 0; i < count; ++i) {
        if (info[i].SessionId == 0) continue;
        HANDLE user = nullptr;
        if (!WTSQueryUserToken(info[i].SessionId, &user)) continue; // nobody signed in there
        TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
        TOKEN_LINKED_TOKEN linked{};
        DWORD n = 0;
        LUID limited{}, elevated{};
        // A UAC administrator's session token is the limited half; its linked token the elevated one.
        if (GetTokenInformation(user, TokenElevationType, &type, sizeof(type), &n) && type == TokenElevationTypeLimited &&
            GetTokenInformation(user, TokenLinkedToken, &linked, sizeof(linked), &n) && linked.LinkedToken &&
            LogonIdOf(user, limited) && LogonIdOf(linked.LinkedToken, elevated)) {
            const std::wstring path = DosDevicesOf(elevated) + L"\\Valve_SteamIPC_Class";
            const std::wstring target = DosDevicesOf(limited) + L"\\Valve_SteamIPC_Class";
            live.insert(path);
            if (!elevatedLinks_.count(path)) {
                HANDLE h = nullptr;
                // Fails while an elevated Steam already made its own event there; tried again later.
                if (CreateLink(path.c_str(), target.c_str(), &h) >= 0) {
                    elevatedLinks_[path] = h;
                    Log("Steam guard: session %lu's elevated programs share its Steam event", (unsigned long)info[i].SessionId);
                }
            }
        }
        if (linked.LinkedToken) CloseHandle(linked.LinkedToken);
        CloseHandle(user);
    }
    WTSFreeMemory(info);
    for (auto it = elevatedLinks_.begin(); it != elevatedLinks_.end();) {
        if (live.count(it->first)) { ++it; continue; }
        CloseHandle(it->second); // that sign-in ended
        it = elevatedLinks_.erase(it);
    }
}

bool SteamGuard::TryLink()
{
    if (link_) return true;
    HANDLE h = nullptr;
    const LONG status = CreateLink(kLinkName, kLinkTarget, &h);
    if (status >= 0) {
        link_ = h;
        Log("Steam guard: Global\\Valve_SteamIPC_Class now points to each account's own copy, so every seat runs its own Steam");
        return true;
    }
    static LONG reported = 0;
    if (status != kNameCollision && status != kTypeMismatch && status != reported) Log("Steam guard: cannot place the per-seat link (0x%08lx)", (unsigned long)status);
    reported = status;
    return false;
}

void SteamGuard::Check()
{
    uint8_t state = DriverReport::SteamNotRunning;
    std::string owner, error;
    // Not kept open: a handle of ours would keep the event alive after Steam exits.
    HANDLE h = TryLink() ? nullptr : OpenEventW(READ_CONTROL | WRITE_DAC, FALSE, kSteamEvent);
    if (link_) {
        state = DriverReport::SteamPerSeat;
    } else if (!h) {
        const DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND) { state = DriverReport::SteamFailed; error = "cannot open Steam's event: error " + std::to_string(e); }
    } else {
        PSID ownerSid = nullptr;
        PACL dacl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        DWORD e = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &ownerSid, nullptr, &dacl, nullptr, &sd);
        if (e != ERROR_SUCCESS) {
            state = DriverReport::SteamFailed;
            error = "cannot read the security of Steam's event: error " + std::to_string(e);
        } else {
            owner = AccountName(ownerSid);
            state = DriverReport::SteamGuarded;
            if (!dacl) { // NULL DACL: any session's Steam can signal it
                LPWSTR sidText = nullptr;
                PSECURITY_DESCRIPTOR mine = nullptr;
                BOOL present = FALSE, defaulted = FALSE;
                PACL newDacl = nullptr;
                e = ERROR_INVALID_SID;
                if (ConvertSidToStringSidW(ownerSid, &sidText)) {
                    const std::wstring sddl = std::wstring(L"D:P(A;;GA;;;") + sidText + L")(A;;GA;;;SY)";
                    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &mine, nullptr) &&
                        GetSecurityDescriptorDacl(mine, &present, &newDacl, &defaulted))
                        e = SetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, newDacl, nullptr);
                    else
                        e = GetLastError();
                    LocalFree(sidText);
                }
                if (mine) LocalFree(mine);
                if (e == ERROR_SUCCESS) {
                    Log("Steam of %s: its machine-wide event is now closed to other accounts, so other seats' Steam leaves it running", owner.c_str());
                } else {
                    state = DriverReport::SteamFailed;
                    error = "cannot change the security of Steam's event: error " + std::to_string(e);
                }
            }
            LocalFree(sd);
        }
        CloseHandle(h);
    }

    std::vector<int32_t> sessions;
    bool scanned = false;
    if (GetTickCount64() >= nextSessionScan_) {
        nextSessionScan_ = GetTickCount64() + 2000;
        sessions = SteamSessions();
        scanned = true;
        if (link_) LinkElevatedHalves();
    }
    bool changed;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!scanned) sessions = sessions_;
        changed = state != state_ || owner != owner_ || error != error_ || sessions != sessions_;
        if (changed && state == DriverReport::SteamFailed && error != error_) Log("Steam guard: %s", error.c_str());
        state_ = state;
        owner_ = owner;
        error_ = error;
        sessions_ = sessions;
    }
    if (changed && onChange_) onChange_();
}

void SteamGuard::Restore()
{
    for (auto& [path, h] : elevatedLinks_) CloseHandle(h);
    elevatedLinks_.clear();
    if (link_) {
        // Steams already running keep their own events; new ones use the real name again.
        CloseHandle(link_);
        link_ = nullptr;
        Log("Steam guard: per-seat link removed");
    }
    HANDLE h = OpenEventW(READ_CONTROL | WRITE_DAC, FALSE, kSteamEvent);
    if (!h) return;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) == ERROR_SUCCESS) {
        // A NULL DACL again, as Steam made it (we are the only ones who change it).
        if (dacl && SetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                    nullptr, nullptr) == ERROR_SUCCESS)
            Log("Steam's machine-wide event is open to every account again");
        LocalFree(sd);
    }
    CloseHandle(h);
}
