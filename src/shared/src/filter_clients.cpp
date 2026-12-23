#include <multiseat/filter_clients.h>
#include <multiseat/strings.h>

#include <cstdio>
#include <cstring>
#include <cwchar>

namespace multiseat {

namespace {

void CopyId(WCHAR (&dst)[MSAC_MAX_ID], const std::string& id)
{
    const std::wstring w = Wide(id);
    wcsncpy_s(dst, w.c_str(), _TRUNCATE);
}

} // namespace

FilterClient::~FilterClient() { Close(); }

void FilterClient::Close()
{
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
}

bool FilterClient::Open()
{
    if (h_ != INVALID_HANDLE_VALUE) return true;
    h_ = CreateFileW(path_, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h_ != INVALID_HANDLE_VALUE) { error_.clear(); return true; }
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) error_ = "not installed, or not attached to any device yet";
    else if (e == ERROR_ACCESS_DENIED) error_ = "access denied (needs SYSTEM or an elevated administrator)";
    else { char b[64]; snprintf(b, sizeof(b), "open failed (error %lu)", e); error_ = b; }
    return false;
}

bool FilterClient::Ioctl(DWORD code, const void* in, DWORD inLen, void* out, DWORD outLen)
{
    DWORD got = 0;
    if (h_ != INVALID_HANDLE_VALUE && DeviceIoControl(h_, code, const_cast<void*>(in), inLen, out, outLen, &got, nullptr)) return true;
    const DWORD e = h_ == INVALID_HANDLE_VALUE ? ERROR_INVALID_HANDLE : GetLastError();
    char b[64];
    snprintf(b, sizeof(b), "request failed (error %lu)", e);
    error_ = b;
    // The control device disappears when the last filtered device goes away; reopen next time.
    if (e == ERROR_DEVICE_REMOVED || e == ERROR_INVALID_HANDLE || e == ERROR_FILE_NOT_FOUND) Close();
    return false;
}

bool AccessClient::SetPolicy(const std::string& instanceId, unsigned long long allowedSessions)
{
    MSAC_POLICY p{};
    CopyId(p.InstanceId, instanceId);
    p.AllowedSessions = allowedSessions;
    return Ioctl(IOCTL_MSAC_SET_POLICY, &p, sizeof(p), nullptr, 0);
}

bool AccessClient::SetSessionMap(const std::vector<std::pair<unsigned long, unsigned long>>& sessionSeat, bool* unsupported)
{
    auto m = std::make_unique<MSAC_SESSION_MAP>();
    memset(m.get(), 0, sizeof(*m));
    for (auto& [session, seat] : sessionSeat) {
        if (m->Count >= MSAC_MAX_MAP) break;
        m->Entries[m->Count].SessionId = session;
        m->Entries[m->Count].Seat = seat;
        ++m->Count;
    }
    const bool ok = Ioctl(IOCTL_MSAC_SET_SESSION_MAP, m.get(), sizeof(*m), nullptr, 0);
    // STATUS_INVALID_DEVICE_REQUEST from an older driver arrives as ERROR_INVALID_FUNCTION (1).
    if (unsupported) *unsupported = !ok && error_ == "request failed (error 1)";
    return ok;
}

bool AccessClient::SetSessionTag(const std::string& instanceId, unsigned long long session)
{
    MSAC_POLICY p{};
    CopyId(p.InstanceId, instanceId);
    p.AllowedSessions = session;
    return Ioctl(IOCTL_MSAC_SET_SESSION_TAG, &p, sizeof(p), nullptr, 0);
}

HANDLE AccessClient::OpenDevice(const std::string& instanceId)
{
    MSAC_POLICY p{};
    CopyId(p.InstanceId, instanceId);
    ULONGLONG h = 0;
    if (!Ioctl(IOCTL_MSAC_OPEN_DEVICE, &p, sizeof(p), &h, sizeof(h))) return nullptr;
    return (HANDLE)(ULONG_PTR)h;
}

bool AccessClient::ClearPolicy(const std::string& instanceId)
{
    MSAC_POLICY p{};
    CopyId(p.InstanceId, instanceId);
    return Ioctl(IOCTL_MSAC_CLEAR_POLICY, &p, sizeof(p), nullptr, 0);
}

std::unique_ptr<MSAC_STATUS> AccessClient::Query()
{
    auto s = std::make_unique<MSAC_STATUS>();
    if (!Ioctl(IOCTL_MSAC_QUERY, nullptr, 0, s.get(), sizeof(MSAC_STATUS))) return nullptr;
    return s;
}

bool InputClient::SetRoute(const std::string& instanceId, ULONG mode, const std::string& targetInstanceId)
{
    MSIN_ROUTE r{};
    CopyId(r.InstanceId, instanceId);
    r.Mode = mode;
    CopyId(r.TargetInstanceId, targetInstanceId);
    return Ioctl(IOCTL_MSIN_SET_ROUTE, &r, sizeof(r), nullptr, 0);
}

bool InputClient::ClearRoute(const std::string& instanceId)
{
    MSIN_ROUTE r{};
    CopyId(r.InstanceId, instanceId);
    return Ioctl(IOCTL_MSIN_CLEAR_ROUTE, &r, sizeof(r), nullptr, 0);
}

bool InputClient::ClearCopy(const std::string& instanceId, const std::string& target)
{
    if (instanceId.empty() || target.empty()) return false; // "" would clear everything
    MSIN_ROUTE r{};
    CopyId(r.InstanceId, instanceId);
    r.Mode = MSIN_MODE_COPY;
    CopyId(r.TargetInstanceId, target);
    return Ioctl(IOCTL_MSIN_CLEAR_ROUTE, &r, sizeof(r), nullptr, 0);
}

ULONG InputClient::Version()
{
    if (!IsOpen()) return 0;
    ULONG v = 0;
    const std::string keep = error_;
    if (!Ioctl(IOCTL_MSIN_VERSION, nullptr, 0, &v, sizeof(v))) { error_ = keep; return 1; } // older driver: no such IOCTL
    return v;
}

std::unique_ptr<MSIN_STATUS> InputClient::Query()
{
    auto s = std::make_unique<MSIN_STATUS>();
    if (!Ioctl(IOCTL_MSIN_QUERY, nullptr, 0, s.get(), sizeof(MSIN_STATUS))) return nullptr;
    return s;
}

bool InputClient::SetHotkey(ULONG slot, ULONG makeCode, ULONG modifiers, bool enabled)
{
    MSIN_HOTKEY h{ slot, makeCode, modifiers, enabled ? 1ul : 0ul };
    return Ioctl(IOCTL_MSIN_SET_HOTKEY, &h, sizeof(h), nullptr, 0);
}

bool InputClient::HotkeyStatus(MSIN_HOTKEY_STATUS& out)
{
    return Ioctl(IOCTL_MSIN_HOTKEY_STATUS, nullptr, 0, &out, sizeof(out));
}

} // namespace multiseat
