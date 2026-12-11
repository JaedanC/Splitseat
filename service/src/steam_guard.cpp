#include "steam_guard.h"

#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>

#include <multiseat/log.h>
#include <multiseat/strings.h>

#include <algorithm>

using namespace multiseat;

namespace {

constexpr wchar_t kSteamEvent[] = L"Global\\Valve_SteamIPC_Class";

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

void SteamGuard::Check()
{
    uint8_t state = DriverReport::SteamNotRunning;
    std::string owner, error;
    // Not kept open: a handle of ours would keep the event alive after Steam exits.
    HANDLE h = OpenEventW(READ_CONTROL | WRITE_DAC, FALSE, kSteamEvent);
    if (!h) {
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
