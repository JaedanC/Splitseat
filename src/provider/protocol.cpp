// Research spike (plan step 3): can a Remote Desktop protocol provider create
// extra interactive sessions on client Windows?
//
// termsrv loads protocol providers as in-proc COM servers named by a WinStation's
// LoadableProtocol_Object value (RDP itself is one: UMRDPProtocolManager in
// rdpcorets.dll). This provider logs every call and QueryInterface termsrv makes,
// and raises a connection when Global\MultiseatProtocolConnect is signalled, so
// we can see how far session creation gets: a new session ID? LogonUI in it?
// What does termsrv ask for (input, video, credentials)?
//
// Log: %ProgramData%\Multiseat\logs\protocol.log (termsrv runs as NETWORK SERVICE).
// Install/trigger: src/provider/spike.ps1.
#include <windows.h>
#include <sddl.h>
#include <wtsprotocol.h>
#include <wtsapi32.h>
#include <dpapi.h>
#include <winternl.h>
#include <setupapi.h>
#include <cfgmgr32.h>

#include <multiseat/pipe.h>
#include <multiseat/protocol.h>
#include <multiseat/seatdisplay_ioctl.h>
#include <multiseat/strings.h>
#include <multiseat/wire.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// {2D3F3AB7-54D6-4DE8-AD1B-A10A5D0753BA}
static const CLSID CLSID_MultiseatProtocolManager = { 0x2d3f3ab7, 0x54d6, 0x4de8, { 0xad, 0x1b, 0xa1, 0x0a, 0x5d, 0x07, 0x53, 0xba } };

static std::atomic<long> g_objects{ 0 }, g_locks{ 0 };

// ------------------------------------------------------------------ logging
static void Log(const char* fmt, ...)
{
    static std::mutex mu;
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[2200];
    const int n = snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%5lu] %s\r\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                           GetCurrentThreadId(), msg);
    std::lock_guard<std::mutex> lock(mu);
    HANDLE f = CreateFileW(L"C:\\ProgramData\\Multiseat\\logs\\protocol.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(f, line, (DWORD)n, &w, nullptr);
        CloseHandle(f);
    }
    OutputDebugStringA(line);
}

static std::string Narrow(const wchar_t* w)
{
    if (!w) return "(null)";
    char b[512];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof(b), nullptr, nullptr);
    return b;
}

static std::string GuidText(REFGUID g)
{
    wchar_t w[64];
    StringFromGUID2(g, w, 64);
    return Narrow(w);
}

// Known interfaces, so the log says which ones termsrv asks for.
static std::string IidName(REFIID iid)
{
    struct { const IID* iid; const char* name; } known[] = {
        { &IID_IUnknown, "IUnknown" },
        { &__uuidof(IWRdsProtocolManager), "IWRdsProtocolManager" },
        { &__uuidof(IWRdsProtocolListener), "IWRdsProtocolListener" },
        { &__uuidof(IWRdsProtocolConnection), "IWRdsProtocolConnection" },
        { &__uuidof(IWRdsProtocolShadowConnection), "IWRdsProtocolShadowConnection" },
        { &__uuidof(IWRdsProtocolLicenseConnection), "IWRdsProtocolLicenseConnection" },
        { &__uuidof(IWRdsProtocolLogonErrorRedirector), "IWRdsProtocolLogonErrorRedirector" },
        { &__uuidof(IWRdsWddmIddProps), "IWRdsWddmIddProps" },
        { &__uuidof(IWRdsWddmIddProps1), "IWRdsWddmIddProps1" },
        { &__uuidof(IWRdsProtocolConnectionSettings), "IWRdsProtocolConnectionSettings" },
        { &__uuidof(IWRdsEnhancedFastReconnectArbitrator), "IWRdsEnhancedFastReconnectArbitrator" },
        { &IID_IMarshal, "IMarshal" },
        { &IID_IClassFactory, "IClassFactory" },
    };
    for (auto& k : known)
        if (IsEqualIID(iid, *k.iid)) return k.name;
    return GuidText(iid);
}

// Spike knobs live on our WinStation key.
static const wchar_t kWinStationKey[] = LR"(SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat)";

static DWORD RegDword(const wchar_t* value, DWORD def)
{
    DWORD v = def, size = sizeof(v);
    RegGetValueW(HKEY_LOCAL_MACHINE, kWinStationKey, value, RRF_RT_DWORD, nullptr, &v, &size);
    return v;
}

// Each seat its own sound device (Remote Desktop audio, played by the service on the seat's
// output). Knob SeatAudio on the WinStation key: on unless 0 (0 = seats play on this PC's devices).
static bool SeatAudioEnabled()
{
    return RegDword(L"SeatAudio", 1) != 0;
}

// termsrv checks access against the listener's security descriptor (an empty one fails
// OnConnected with ERROR_UNKNOWN_REVISION). Self-relative, CoTaskMemAlloc'd: the caller frees it.
// SYSTEM, Administrators and interactive users get full WinStation access.
static void ListenerSecurity(WRDS_LISTENER_SETTINGS_1& s)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    ULONG size = 0;
    s.SecurityDescriptorSize = 0;
    s.pSecurityDescriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:SYG:SYD:(A;;0xF03FF;;;SY)(A;;0xF03FF;;;BA)(A;;0xF03FF;;;WD)", SDDL_REVISION_1,
                                                              &sd, &size)) {
        Log("  ListenerSecurity: SDDL failed, error %lu", GetLastError());
        return;
    }
    s.pSecurityDescriptor = (PBYTE)CoTaskMemAlloc(size);
    if (s.pSecurityDescriptor) {
        memcpy(s.pSecurityDescriptor, sd, size);
        s.SecurityDescriptorSize = size;
    }
    LocalFree(sd);
}

// Seat credentials stored by `spike.ps1 setcred` (DPAPI, machine scope): "user\0password\0".
// Never logged. Returns false if none are stored.
static bool LoadCredential(wchar_t (&user)[WTS_USERNAME_LENGTH + 1], wchar_t (&password)[WTS_PASSWORD_LENGTH + 1])
{
    user[0] = password[0] = 0;
    HANDLE f = CreateFileW(LR"(C:\ProgramData\Multiseat\spike\seat.cred)", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BYTE blob[4096];
    DWORD size = 0;
    const BOOL read = ReadFile(f, blob, sizeof(blob), &size, nullptr);
    CloseHandle(f);
    if (!read || !size) return false;
    const wchar_t entropyText[] = L"MultiseatSpike";
    DATA_BLOB in{ size, blob }, entropy{ (DWORD)(wcslen(entropyText) * sizeof(wchar_t)), (BYTE*)entropyText }, out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        Log("  stored credentials cannot be decrypted: error %lu", GetLastError());
        return false;
    }
    const wchar_t* u = (const wchar_t*)out.pbData;
    const size_t chars = out.cbData / sizeof(wchar_t);
    const size_t ulen = wcsnlen(u, chars);
    bool ok = ulen + 1 < chars;
    if (ok) {
        wcsncpy_s(user, u, _TRUNCATE);
        wcsncpy_s(password, u + ulen + 1, _TRUNCATE);
    }
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok;
}

// ------------------------------------------------------------------ COM boilerplate
template <class Derived, class... Interfaces>
class ComObject : public Interfaces... {
public:
    ComObject() { ++g_objects; }
    virtual ~ComObject() { --g_objects; }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG r = --refs_;
        if (!r) delete static_cast<Derived*>(this);
        return r;
    }
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualIID(iid, IID_IUnknown)) *out = static_cast<IUnknown*>(static_cast<typename First<Interfaces...>::type*>(this));
        else ((IsEqualIID(iid, __uuidof(Interfaces)) && (*out = static_cast<Interfaces*>(this))) || ...);
        if (*out) { AddRef(); return S_OK; }
        Log("%s::QueryInterface(%s) -> E_NOINTERFACE", Derived::kName, IidName(iid).c_str());
        return E_NOINTERFACE;
    }

private:
    template <class T, class...> struct First { using type = T; };
    std::atomic<ULONG> refs_{ 1 };
};

static std::string HandleInfo(HANDLE_PTR h); // RDP shim section

// \\?\GLOBALROOT path of the PDO of the HID collection whose parent is the vinput node
// VHF\HID_DEVICE_SYSTEM_VHF\...&<tag> (PDO names change whenever the device is recreated).
static std::wstring CollectionPdoPath(const wchar_t* tag)
{
    const std::wstring suffix = std::wstring(L"&") + tag;
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return {};
    std::wstring result;
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    for (DWORD i = 0; result.empty() && SetupDiEnumDeviceInfo(set, i, &dev); ++i) {
        DEVINST parent = 0;
        wchar_t parentId[MAX_DEVICE_ID_LEN] = {};
        if (CM_Get_Parent(&parent, dev.DevInst, 0) != CR_SUCCESS || CM_Get_Device_IDW(parent, parentId, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS) continue;
        const size_t n = wcslen(parentId);
        if (wcsncmp(parentId, L"VHF\\", 4) != 0 || n < suffix.size() || _wcsicmp(parentId + n - suffix.size(), suffix.c_str()) != 0) continue;
        wchar_t pdo[256] = {};
        if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_PHYSICAL_DEVICE_OBJECT_NAME, nullptr, (BYTE*)pdo, sizeof(pdo), nullptr))
            result = std::wstring(LR"(\\?\GLOBALROOT)") + pdo;
    }
    SetupDiDestroyDeviceInfoList(set);
    return result;
}

// ------------------------------------------------------------------ logon messages
// LogonUI in the session routes statuses, message boxes and logon errors to the protocol
// (they would go to the RDP client). The client-Windows "Another user is signed in ... sign in
// anyway?" question is the one a seat must answer itself.
static const char* ResponseName(WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE r)
{
    switch (r) {
    case WRDS_LOGON_ERR_NOT_HANDLED: return "NOT_HANDLED";
    case WRDS_LOGON_ERR_HANDLED_SHOW: return "HANDLED_SHOW";
    case WRDS_LOGON_ERR_HANDLED_DONT_SHOW: return "HANDLED_DONT_SHOW";
    case WRDS_LOGON_ERR_HANDLED_DONT_SHOW_START_OVER: return "HANDLED_DONT_SHOW_START_OVER";
    default: return "INVALID";
    }
}

class LogonRedirector final : public ComObject<LogonRedirector, IWRdsProtocolLogonErrorRedirector> {
public:
    static constexpr const char* kName = "LogonRedirector";
    explicit LogonRedirector(ULONG n) : n_(n) {}
    STDMETHODIMP OnBeginPainting() override { Log("#%lu Logon: OnBeginPainting", n_); return S_OK; }
    STDMETHODIMP RedirectStatus(LPCWSTR message, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* r) override
    {
        *r = WRDS_LOGON_ERR_NOT_HANDLED;
        Log("#%lu Logon: status '%s' -> %s", n_, Narrow(message).c_str(), ResponseName(*r));
        return S_OK;
    }
    STDMETHODIMP RedirectMessage(LPCWSTR caption, LPCWSTR message, UINT type, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* r) override
    {
        *r = (WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE)RegDword(L"SpikeRedirectResponse", WRDS_LOGON_ERR_NOT_HANDLED);
        Log("#%lu Logon: message '%s' / '%s' (type 0x%x) -> %s", n_, Narrow(caption).c_str(), Narrow(message).c_str(), type, ResponseName(*r));
        return S_OK;
    }
    STDMETHODIMP RedirectLogonError(LONG status, LONG substatus, LPCWSTR caption, LPCWSTR message, UINT type,
                                    WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE* r) override
    {
        *r = WRDS_LOGON_ERR_NOT_HANDLED;
        Log("#%lu Logon: error 0x%08lx/0x%08lx '%s' / '%s' (type 0x%x) -> %s", n_, status, substatus, Narrow(caption).c_str(),
            Narrow(message).c_str(), type, ResponseName(*r));
        return S_OK;
    }

private:
    ULONG n_;
};

// ------------------------------------------------------------------ licensing
// We stand in for the RDP client in the licensing exchange. termsrv sends licence
// messages (SendClientLicense) and may ask for the client's reply (RequestClientLicense).
class License final : public ComObject<License, IWRdsProtocolLicenseConnection> {
public:
    static constexpr const char* kName = "License";
    explicit License(ULONG n) : n_(n) {}

    STDMETHODIMP RequestLicensingCapabilities(PWRDS_LICENSE_CAPABILITIES caps, ULONG* size) override
    {
        Log("#%lu License::RequestLicensingCapabilities(buffer %lu bytes, struct %zu)", n_, size ? *size : 0, sizeof(*caps));
        if (!caps || !size || *size < sizeof(*caps)) return E_INVALIDARG;
        ZeroMemory(caps, sizeof(*caps));
        caps->KeyExchangeAlg = 1; // KEY_EXCHANGE_ALG_RSA
        caps->ProtocolVer = WTS_LICENSE_CURRENT_PROTOCOL_VERSION;
        caps->fAuthenticateServer = FALSE;
        caps->CertType = WTS_CERT_TYPE_PROPRIETORY;
        const char name[] = "MULTISEAT-SEAT";
        caps->cbClientName = sizeof(name);
        memcpy(caps->rgbClientName, name, sizeof(name));
        *size = sizeof(*caps);
        return S_OK;
    }
    STDMETHODIMP SendClientLicense(PBYTE data, ULONG size) override
    {
        char hex[3 * 24 + 1] = {};
        for (ULONG i = 0; i < size && i < 24; ++i) snprintf(hex + 3 * i, 4, "%02x ", data[i]);
        Log("#%lu License::SendClientLicense(%lu bytes: %s)", n_, size, hex);
        return S_OK;
    }
    STDMETHODIMP RequestClientLicense(PBYTE, ULONG reserve2, PBYTE, ULONG* size) override
    {
        Log("#%lu License::RequestClientLicense(reserve2 %lu, buffer %lu) -> E_NOTIMPL", n_, reserve2, size ? *size : 0);
        return E_NOTIMPL;
    }
    STDMETHODIMP ProtocolComplete(ULONG complete) override
    {
        Log("#%lu License::ProtocolComplete(%lu)", n_, complete);
        return S_OK;
    }

private:
    ULONG n_;
};

// ------------------------------------------------------------------ connection
class Connection final : public ComObject<Connection, IWRdsProtocolConnection, IWRdsWddmIddProps, IWRdsWddmIddProps1> {
public:
    static constexpr const char* kName = "Connection";
    explicit Connection(ULONG n) : n_(n) { Log("Connection #%lu created", n_); }
    ~Connection() override
    {
        SecureZeroMemory(password_, sizeof(password_));
        CloseDisplay();
        Log("Connection #%lu destroyed", n_);
    }

    IWRdsProtocolConnectionCallback* callback = nullptr;

    // A connection the service asked for (StartSeatSession): the seat and its account. No account:
    // a connection without sign-in (LogonUI), which the service moves the seat's disconnected
    // session onto (WTSConnectSession).
    void SetSeat(int seat, const std::wstring& user, const std::wstring& domain, const std::wstring& password)
    {
        seat_ = seat;
        wcsncpy_s(user_, user.c_str(), _TRUNCATE);
        wcsncpy_s(domain_, domain.c_str(), _TRUNCATE);
        wcsncpy_s(password_, password.c_str(), _TRUNCATE);
        hasCreds_ = !user.empty();
        fromService_ = true;
    }
    bool FillCredentials(WCHAR (&user)[WTS_USERNAME_LENGTH + 1], WCHAR (&domain)[WTS_DOMAIN_LENGTH + 1],
                         WCHAR (&password)[WTS_PASSWORD_LENGTH + 1])
    {
        if (hasCreds_) {
            wcsncpy_s(user, user_, _TRUNCATE);
            wcsncpy_s(domain, domain_, _TRUNCATE);
            wcsncpy_s(password, password_, _TRUNCATE);
            return true;
        }
        if (fromService_) return false;
        if (!LoadCredential(user, password)) return false; // spike: spike.ps1 setcred
        wcsncpy_s(domain, L".", _TRUNCATE);
        return true;
    }
    int Seat() const { return seat_ >= 0 ? seat_ : (int)RegDword(L"SpikeSeat", 0) - 1; }

    STDMETHODIMP GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector** pp) override
    {
        *pp = new LogonRedirector(n_);
        Log("#%lu GetLogonErrorRedirector -> spike redirector", n_);
        return S_OK;
    }
    STDMETHODIMP AcceptConnection() override { Log("#%lu AcceptConnection", n_); return S_OK; }
    STDMETHODIMP GetClientData(WRDS_CLIENT_DATA* d) override
    {
        Log("#%lu GetClientData", n_);
        ZeroMemory(d, sizeof(*d));
        d->fEnableWindowsKey = TRUE;
        // Stored seat credentials: auto-logon. None: the session shows LogonUI.
        d->fInheritAutoLogon = FillCredentials(d->UserName, d->Domain, d->Password);
        Log("#%lu   auto-logon: %s", n_, d->fInheritAutoLogon ? Narrow(d->UserName).c_str() : "no (no stored credentials)");
        d->fInheritInitialProgram = FALSE;
        d->fMouse = TRUE;
        // RDP performance flags (TS_PERF_*). Most are "disable X" bits; font smoothing and
        // desktop composition are "enable" bits, so 0 means no ClearType/anti-aliased text in
        // the seat's session. The seat's screen is local, so leave everything on.
        d->PerformanceFlags = 0x00000080 /* TS_PERF_ENABLE_FONT_SMOOTHING */ | 0x00000100 /* TS_PERF_ENABLE_DESKTOP_COMPOSITION */;
        // Seat audio (SeatAudio, see SeatAudioEnabled): Remote Desktop audio redirection. The
        // session gets its own "Remote Audio" device (rdpendp.dll, WTS_QUERY_AUDIOENUM_DLL) whose
        // sound comes to us over an audio channel (CreateVirtualChannel), and the service plays
        // it on the seat's own output. Off: "leave audio at the remote computer", the seat plays
        // on this PC's devices and shares Windows' one default output with every other seat.
        d->fRemoteConsoleAudio = SeatAudioEnabled() ? FALSE : TRUE;
        d->ColorDepth = 32;              // WRDS uses bits per pixel here
        d->HRes = (USHORT)RegDword(L"SpikeSeatWidth", 1920);
        d->VRes = (USHORT)RegDword(L"SpikeSeatHeight", 1080);
        d->ProtocolType = (USHORT)RegDword(L"SpikeProtocolType", WTS_PROTOCOL_TYPE_RDP);
        d->KeyboardLayout = 0x409;
        d->KeyboardType = 4;
        d->KeyboardFunctionKey = 12;
        d->ActiveInputLocale = 0x409;
        wcsncpy_s(d->ProtocolName, L"MSEAT", _TRUNCATE);
        wcsncpy_s(d->ClientName, L"MULTISEAT-SEAT", _TRUNCATE);
        wcsncpy_s(d->ClientAddress, L"127.0.0.1", _TRUNCATE);
        return S_OK;
    }
    STDMETHODIMP GetClientMonitorData(UINT* count, UINT* primary) override
    {
        Log("#%lu GetClientMonitorData -> 1 monitor", n_);
        *count = 1;
        *primary = 0;
        return S_OK;
    }
    STDMETHODIMP GetUserCredentials(WRDS_USER_CREDENTIAL* c) override
    {
        ZeroMemory(c, sizeof(*c));
        if (!FillCredentials(c->UserName, c->Domain, c->Password)) {
            Log("#%lu GetUserCredentials -> E_NOTIMPL (no stored credentials)", n_);
            return E_NOTIMPL;
        }
        Log("#%lu GetUserCredentials -> %s", n_, Narrow(c->UserName).c_str());
        return S_OK;
    }
    STDMETHODIMP GetLicenseConnection(IWRdsProtocolLicenseConnection** pp) override
    {
        *pp = new License(n_);
        Log("#%lu GetLicenseConnection -> spike license connection", n_);
        return S_OK;
    }
    STDMETHODIMP AuthenticateClientToSession(WRDS_SESSION_ID* s) override
    {
        Log("#%lu AuthenticateClientToSession(session %lu) -> E_NOTIMPL", n_, s ? s->SessionId : ~0ul);
        return E_NOTIMPL;
    }
    STDMETHODIMP NotifySessionId(WRDS_SESSION_ID* s, HANDLE_PTR h) override
    {
        Log("#%lu NotifySessionId: SESSION %lu (guid %s, handle %p)", n_, s->SessionId, GuidText(s->SessionUniqueGuid).c_str(), (void*)h);
        session_ = s->SessionId;
        if (Seat() >= 0) RequestSeatInput((DWORD)Seat(), s->SessionId);
        return S_OK;
    }

    // The session ID is known now, before GetInputHandles: ask MultiseatService (SYSTEM) to make
    // the seat's virtual keyboard/mouse this session's input. It tags them for the session,
    // recreates them, opens them from kernel mode and duplicates the handles into this process.
    void RequestSeatInput(DWORD seat, ULONG session)
    {
        const ULONGLONG start = GetTickCount64();
        DWORD err = 0;
        auto ch = multiseat::PipeChannel::Connect(multiseat::kServicePipeName, &err);
        if (!ch) { Log("#%lu   seat input: cannot reach MultiseatService (error %lu)", n_, err); return; }
        multiseat::Writer hello(multiseat::MsgType::Hello);
        hello.u32(multiseat::kProtocolVersion);
        hello.u8((uint8_t)multiseat::ClientRole::Provider);
        hello.str("termsrv protocol provider");
        multiseat::Writer req(multiseat::MsgType::SeatInputRequest);
        req.u8((uint8_t)seat);
        req.u32(session);
        if (!ch->Write(hello.data()) || !ch->Write(req.data())) { Log("#%lu   seat input: write failed", n_); return; }
        std::string msg;
        while (ch->Read(msg, nullptr, 25000)) {
            multiseat::Reader r(msg);
            if (r.type() == multiseat::MsgType::Error) { Log("#%lu   seat input: service error: %s", n_, r.str().c_str()); return; }
            if (r.type() != multiseat::MsgType::SeatInputReply) continue; // Welcome
            const bool ok = r.u8() != 0;
            const uint64_t k = r.u64(), m = r.u64();
            const std::string error = r.str();
            if (!ok) { Log("#%lu   seat input: service refused: %s", n_, error.c_str()); return; }
            seatKeyboard_ = (HANDLE_PTR)k;
            seatMouse_ = (HANDLE_PTR)m;
            Log("#%lu   seat %lu input for session %lu after %llu ms: keyboard %s, mouse %s", n_, seat + 1, session, GetTickCount64() - start,
                HandleInfo(seatKeyboard_).c_str(), HandleInfo(seatMouse_).c_str());
            return;
        }
        Log("#%lu   seat input: no answer from MultiseatService", n_);
    }
    HANDLE_PTR seatKeyboard_ = 0, seatMouse_ = 0;
    int seat_ = -1;
    ULONG session_ = 0;
    bool hasCreds_ = false, fromService_ = false, loggedOn_ = false;
    WCHAR user_[WTS_USERNAME_LENGTH + 1] = {}, domain_[WTS_DOMAIN_LENGTH + 1] = {}, password_[WTS_PASSWORD_LENGTH + 1] = {};
    // RDP returns read handles on per-session Keyboard/Mouse-class stacks (terminpt + kbdclass);
    // win32k reads KEYBOARD/MOUSE_INPUT_DATA from them. Experiment: hand the session a seat's
    // own virtual keyboard/mouse instead (device paths in SpikeKeyboardDevice / SpikeMouseDevice,
    // e.g. \\?\GLOBALROOT\Device\0000002a = the HID collection PDO of KBD92).
    STDMETHODIMP GetInputHandles(HANDLE_PTR* kbd, HANDLE_PTR* mouse, HANDLE_PTR* beep) override
    {
        *kbd = *mouse = *beep = 0;
        auto open = [&](const wchar_t* value, const char* what) -> HANDLE_PTR {
            // A handle a SYSTEM broker already put into this process (MultiseatAccessCtl open-for):
            // kbdclass/mouclass only accept readers opened from kernel mode. One use each.
            const std::wstring handleValue = std::wstring(value) + L"Handle";
            ULONGLONG brokered = 0;
            DWORD hsize = sizeof(brokered);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, kWinStationKey, handleValue.c_str(), RRF_RT_QWORD, nullptr, &brokered, &hsize) == ERROR_SUCCESS && brokered) {
                HKEY k;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kWinStationKey, 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
                    RegDeleteValueW(k, handleValue.c_str());
                    RegCloseKey(k);
                }
                Log("#%lu   %s: brokered %s", n_, what, HandleInfo((HANDLE_PTR)brokered).c_str());
                return (HANDLE_PTR)brokered;
            }
            wchar_t tag[64] = {};
            DWORD size = sizeof(tag);
            if (RegGetValueW(HKEY_LOCAL_MACHINE, kWinStationKey, value, RRF_RT_REG_SZ, nullptr, tag, &size) != ERROR_SUCCESS || !tag[0]) {
                Log("#%lu   %s: none configured", n_, what);
                return 0;
            }
            const std::wstring path = CollectionPdoPath(tag);
            if (path.empty()) {
                Log("#%lu   %s: no HID collection under a VHF node ending '&%s'", n_, what, Narrow(tag).c_str());
                return 0;
            }
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                Log("#%lu   %s: cannot open %s: error %lu", n_, what, Narrow(path.c_str()).c_str(), GetLastError());
                return 0;
            }
            Log("#%lu   %s: %s", n_, what, HandleInfo((HANDLE_PTR)h).c_str());
            return (HANDLE_PTR)h;
        };
        if (seatKeyboard_ || seatMouse_) { // from the input helper; handed over exactly once
            *kbd = seatKeyboard_;
            *mouse = seatMouse_;
            seatKeyboard_ = seatMouse_ = 0;
            Log("#%lu GetInputHandles -> seat keyboard %p, mouse %p (helper)", n_, (void*)*kbd, (void*)*mouse);
            return S_OK;
        }
        *kbd = open(L"SpikeKeyboardDevice", "keyboard");
        *mouse = open(L"SpikeMouseDevice", "mouse");
        Log("#%lu GetInputHandles -> keyboard %p, mouse %p", n_, (void*)*kbd, (void*)*mouse);
        return S_OK;
    }
    STDMETHODIMP GetVideoHandle(HANDLE_PTR* video) override
    {
        *video = 0;
        Log("#%lu GetVideoHandle -> none", n_);
        return S_OK;
    }
    STDMETHODIMP ConnectNotify(ULONG session) override { Log("#%lu ConnectNotify(session %lu)", n_, session); return S_OK; }
    STDMETHODIMP IsUserAllowedToLogon(ULONG session, HANDLE_PTR, WCHAR* domain, WCHAR* user) override
    {
        Log("#%lu IsUserAllowedToLogon(session %lu, %s\\%s) -> S_OK", n_, session, Narrow(domain).c_str(), Narrow(user).c_str());
        return S_OK;
    }
    STDMETHODIMP SessionArbitrationEnumeration(HANDLE_PTR, BOOL singlePerUser, ULONG*, ULONG* count) override
    {
        // RDP's provider returns E_NOTIMPL and lets termsrv arbitrate (reconnect the user's
        // disconnected session when single-session-per-user is on). SpikeNewSessionAlways=1: 0 sessions.
        if (RegDword(L"SpikeNewSessionAlways", 0)) {
            Log("#%lu SessionArbitrationEnumeration(singleSessionPerUser=%d) -> 0 (always a new session)", n_, singlePerUser);
            if (count) *count = 0;
            return S_OK;
        }
        Log("#%lu SessionArbitrationEnumeration(singleSessionPerUser=%d, capacity %lu) -> E_NOTIMPL (termsrv arbitrates)", n_, singlePerUser,
            count ? *count : 0);
        return E_NOTIMPL;
    }
    STDMETHODIMP LogonNotify(HANDLE_PTR, WCHAR* user, WCHAR* domain, WRDS_SESSION_ID* s, PWRDS_CONNECTION_SETTINGS) override
    {
        Log("#%lu LogonNotify: %s\\%s signed in to session %lu", n_, Narrow(domain).c_str(), Narrow(user).c_str(), s ? s->SessionId : ~0ul);
        loggedOn_ = true;
        SecureZeroMemory(password_, sizeof(password_)); // signed in: not needed any more
        if (seat_ >= 0) SendSeatEvent(seat_, s ? s->SessionId : session_, multiseat::SeatSessionEventKind::LoggedOn);
        return S_OK;
    }
    STDMETHODIMP PreDisconnect(ULONG reason) override { Log("#%lu PreDisconnect(reason %lu)", n_, reason); return S_OK; }
    STDMETHODIMP DisconnectNotify() override { Log("#%lu DisconnectNotify", n_); return S_OK; }
    STDMETHODIMP Close() override
    {
        Log("#%lu Close", n_);
        if (seat_ >= 0)
            SendSeatEvent(seat_, session_, loggedOn_ ? multiseat::SeatSessionEventKind::Closed : multiseat::SeatSessionEventKind::Failed);
        seat_ = -1; // once
        if (callback) { callback->Release(); callback = nullptr; }
        return S_OK;
    }

    // Tell the service, off termsrv's thread (a pipe round trip must not hold up the logon).
    static void SendSeatEvent(int seat, ULONG session, multiseat::SeatSessionEventKind kind)
    {
        struct Ev { int seat; ULONG session; multiseat::SeatSessionEventKind kind; };
        auto* ev = new Ev{ seat, session, kind };
        HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            std::unique_ptr<Ev> e(static_cast<Ev*>(p));
            DWORD err = 0;
            auto ch = multiseat::PipeChannel::Connect(multiseat::kServicePipeName, &err);
            if (!ch) { Log("Seat event: cannot reach MultiseatService (error %lu)", err); return 0; }
            multiseat::Writer hello(multiseat::MsgType::Hello);
            hello.u32(multiseat::kProtocolVersion);
            hello.u8((uint8_t)multiseat::ClientRole::Provider);
            hello.str("termsrv protocol provider");
            multiseat::Writer w(multiseat::MsgType::SeatSessionEvent);
            w.u8((uint8_t)e->seat);
            w.u32(e->session);
            w.u8((uint8_t)e->kind);
            ch->Write(hello.data());
            ch->Write(w.data());
            std::string welcome;
            ch->Read(welcome, nullptr, 2000); // let the service read both before we close
            return 0;
        }, ev, 0, nullptr);
        if (t) CloseHandle(t); else delete ev;
    }
    STDMETHODIMP GetProtocolStatus(WRDS_PROTOCOL_STATUS* st) override
    {
        ZeroMemory(st, sizeof(*st));
        return S_OK;
    }
    STDMETHODIMP GetLastInputTime(ULONG64* t) override
    {
        *t = 0;
        return S_OK;
    }
    STDMETHODIMP SetErrorInfo(ULONG err) override { Log("#%lu SetErrorInfo(%lu / 0x%lx)", n_, err, err); return S_OK; }
    STDMETHODIMP CreateVirtualChannel(CHAR* name, BOOL isStatic, ULONG prio, ULONG_PTR* ch) override
    {
        *ch = 0;
        // Device redirection (RDPDR): the session's redirector (umrdp.dll, CDrNotify::NotifyConnect)
        // opens it first and stops if it cannot, before it opens the audio channel. Accept it and
        // ignore what comes (nothing is redirected: no drives, printers...).
        if (name && SeatAudioEnabled() && _stricmp(name, "RDPDR") == 0) {
            HANDLE ours = OpenSinkChannel();
            if (ours) {
                *ch = (ULONG_PTR)ours;
                Log("#%lu CreateVirtualChannel(%s, static=%d, priority %lu) -> accepted, ignored (lets the audio channel open)", n_, name, isStatic, prio);
                return S_OK;
            }
        }
        if (name && SeatAudioEnabled() && IsAudioChannel(name)) {
            // On a thread of its own: termsrv asks for dynamic channels while impersonating the
            // session's user, who may not open the service's process to hand it the channel.
            HANDLE ours = nullptr;
            std::thread([&] { ours = OpenSeatAudioChannel(name, isStatic != FALSE); }).join();
            if (ours) {
                *ch = (ULONG_PTR)ours;
                Log("#%lu CreateVirtualChannel(%s, static=%d, priority %lu) -> seat audio channel %s", n_, name, isStatic, prio,
                    HandleInfo((HANDLE_PTR)ours).c_str());
                return S_OK;
            }
        }
        Log("#%lu CreateVirtualChannel(%s, static=%d, priority %lu) -> E_NOTIMPL", n_, name ? name : "(null)", isStatic, prio);
        return E_NOTIMPL;
    }

    // Remote Desktop audio output: the dynamic channels (MS-RDPEA over DVC) and the static one.
    static bool IsAudioChannel(const char* name)
    {
        return _stricmp(name, "AUDIO_PLAYBACK_DVC") == 0 || _stricmp(name, "AUDIO_PLAYBACK_LOSSY_DVC") == 0 || _stricmp(name, "rdpsnd") == 0;
    }

    // The client side of device redirection (MS-RDPEFS), as little as there is: announce, name,
    // general capabilities, no devices. The session's redirector starts its audio output only once
    // this handshake is done. Runs until the session closes the channel.
    static void RdpdrClient(HANDLE h)
    {
        constexpr uint16_t CORE = 0x4472, SERVER_ANNOUNCE = 0x496E, CLIENTID_CONFIRM = 0x4343, CLIENT_NAME = 0x434E,
                           SERVER_CAPABILITY = 0x5350, CLIENT_CAPABILITY = 0x4350, DEVICELIST_ANNOUNCE = 0x4441;
        auto put16 = [](std::string& s, uint16_t v) { s.push_back((char)(v & 0xFF)); s.push_back((char)(v >> 8)); };
        auto put32 = [&](std::string& s, uint32_t v) { put16(s, (uint16_t)v); put16(s, (uint16_t)(v >> 16)); };
        auto send = [&](const std::string& s) {
            DWORD wrote = 0;
            WriteFile(h, s.data(), (DWORD)s.size(), &wrote, nullptr);
        };
        unsigned char buf[8192];
        DWORD got = 0;
        uint32_t clientId = 0;
        for (;;) {
            const BOOL ok = ReadFile(h, buf, sizeof(buf), &got, nullptr);
            if (!ok && GetLastError() != ERROR_MORE_DATA) break;
            if (got < 4) continue;
            const uint16_t component = (uint16_t)(buf[0] | (buf[1] << 8)), packet = (uint16_t)(buf[2] | (buf[3] << 8));
            if (component != CORE) continue;
            std::string out;
            if (packet == SERVER_ANNOUNCE && got >= 12) {
                clientId = (uint32_t)buf[8] | ((uint32_t)buf[9] << 8) | ((uint32_t)buf[10] << 16) | ((uint32_t)buf[11] << 24);
                put16(out, CORE); put16(out, CLIENTID_CONFIRM); put16(out, 1); put16(out, 0x000C); put32(out, clientId);
                send(out);
                static const wchar_t kClientName[] = L"MULTISEAT";
                std::string name;
                put16(name, CORE); put16(name, CLIENT_NAME); put32(name, 1 /* Unicode */); put32(name, 0); put32(name, sizeof(kClientName));
                name.append((const char*)kClientName, sizeof(kClientName));
                send(name);
                Log("  device redirection: announce answered (client %lu)", clientId);
            } else if (packet == SERVER_CAPABILITY) {
                put16(out, CORE); put16(out, CLIENT_CAPABILITY); put16(out, 1); put16(out, 0);
                put16(out, 1 /* CAP_GENERAL_TYPE */); put16(out, 44); put32(out, 2 /* GENERAL_CAPABILITY_VERSION_02 */);
                put32(out, 0); put32(out, 0);             // osType, osVersion
                put16(out, 1); put16(out, 0x000C);       // protocol 1.12
                put32(out, 0x0000FFFF); put32(out, 0);   // ioCode1, ioCode2
                put32(out, 0x7);                         // extendedPDU: device remove, display name, user logged on
                put32(out, 0); put32(out, 0); put32(out, 0);
                send(out);
                Log("  device redirection: capabilities answered");
            } else if (packet == CLIENTID_CONFIRM) {
                put16(out, CORE); put16(out, DEVICELIST_ANNOUNCE); put32(out, 0); // no devices
                send(out);
                Log("  device redirection: ready (no devices)");
            }
        }
        Log("  device redirection channel closed (error %lu)", GetLastError());
    }

    // A channel only Multiseat's minimal device-redirection client answers (RDPDR).
    HANDLE OpenSinkChannel()
    {
        static std::atomic<ULONG> counter{ 0 };
        wchar_t name[96];
        swprintf_s(name, LR"(\\.\pipe\multiseat.sink.%lu.%lu)", GetCurrentProcessId(), ++counter);
        HANDLE server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64 * 1024, 64 * 1024, 0,
                                         nullptr);
        if (server == INVALID_HANDLE_VALUE) return nullptr;
        HANDLE client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (client == INVALID_HANDLE_VALUE) { CloseHandle(server); return nullptr; }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(client, &mode, nullptr, nullptr);
        HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            HANDLE h = (HANDLE)p;
            RdpdrClient(h);
            CloseHandle(h);
            return 0;
        }, server, 0, nullptr);
        if (!t) { CloseHandle(server); CloseHandle(client); return nullptr; }
        CloseHandle(t);
        return client;
    }

    // A pipe for the channel: termsrv gets our end (it hands it to the session's redirector,
    // umrdp, which sends the seat's sound on it), the service opens the other end by name.
    // Message mode keeps the audio PDUs whole. Returns termsrv's end, or null.
    HANDLE OpenSeatAudioChannel(const char* channel, bool isStatic)
    {
        // The service creates the pipe and keeps its server end; we open the client end and
        // termsrv gets that, exactly like Remote Desktop's own TSVCPIPE channel pipes.
        DWORD err = 0;
        auto svc = multiseat::PipeChannel::Connect(multiseat::kServicePipeName, &err);
        std::string pipeName;
        if (svc) {
            multiseat::Writer hello(multiseat::MsgType::Hello);
            hello.u32(multiseat::kProtocolVersion);
            hello.u8((uint8_t)multiseat::ClientRole::Provider);
            hello.str("termsrv protocol provider");
            multiseat::Writer w(multiseat::MsgType::SeatAudioChannel);
            w.u8((uint8_t)std::max(Seat(), 0));
            w.u32(session_);
            w.str(std::string(channel) + (isStatic ? " (static)" : ""));
            std::string reply;
            if (svc->Write(hello.data()) && svc->Write(w.data())) {
                while (svc->Read(reply, nullptr, 3000)) {
                    multiseat::Reader r(reply);
                    if (r.type() == multiseat::MsgType::Ack) { pipeName = r.str(); break; }
                    if (r.type() == multiseat::MsgType::Error) { Log("#%lu   seat audio: service: %s", n_, r.str().c_str()); break; }
                }
            }
            err = GetLastError();
        }
        if (pipeName.empty()) {
            Log("#%lu   seat audio: MultiseatService did not take the channel (error %lu)", n_, err);
            return nullptr;
        }
        HANDLE ours = CreateFileW(Wide(pipeName).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (ours == INVALID_HANDLE_VALUE) {
            Log("#%lu   seat audio: cannot open %s: error %lu", n_, pipeName.c_str(), GetLastError());
            return nullptr;
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(ours, &mode, nullptr, nullptr);
        return ours;
    }
    STDMETHODIMP QueryProperty(GUID type, ULONG in, ULONG out, PWRDS_PROPERTY_VALUE, PWRDS_PROPERTY_VALUE values) override
    {
        // Private properties RDP's provider answers with ULONG 0 (seen through the RDP shim).
        // {2918DB60-...} is asked as a session's display comes up: E_NOTIMPL there makes termsrv
        // drop the session (reason 17) as soon as our seat display sets its layout.
        static const GUID ulongZero[] = {
            { 0x2918db60, 0x6cae, 0x42a8, { 0x99, 0x45, 0x81, 0x28, 0xd7, 0xdd, 0x8e, 0x71 } },
            { 0xd1a771d3, 0x7126, 0x4f80, { 0xa7, 0x60, 0xe1, 0x33, 0x2d, 0x04, 0xff, 0x6e } },
            { 0xeaa68a24, 0x8e37, 0x4e87, { 0x85, 0x1e, 0x53, 0xe4, 0x9a, 0x8f, 0x3a, 0x51 } },
        };
        for (const GUID& g : ulongZero)
            if (IsEqualGUID(type, g) && out >= 1 && values) {
                values[0].Type = WTS_VALUE_TYPE_ULONG;
                values[0].u.ulVal = 0;
                Log("#%lu QueryProperty(%s) -> ulong 0", n_, GuidText(type).c_str());
                return S_OK;
            }
        // Seat audio: the session's audio endpoint is Remote Desktop's own (see GetClientData).
        // [string, size_is(size)] in the IDL: size in characters, the caller frees the string.
        if (IsEqualGUID(type, WTS_QUERY_AUDIOENUM_DLL) && out >= 1 && values && SeatAudioEnabled()) {
            static const wchar_t kDll[] = L"rdpendp.dll";
            auto* s = (WCHAR*)CoTaskMemAlloc(sizeof(kDll));
            if (s) {
                memcpy(s, kDll, sizeof(kDll));
                values[0].Type = WTS_VALUE_TYPE_STRING;
                values[0].u.strVal.size = ARRAYSIZE(kDll);
                values[0].u.strVal.pstrVal = s;
                Log("#%lu QueryProperty(WTS_QUERY_AUDIOENUM_DLL) -> 'rdpendp.dll'", n_);
                return S_OK;
            }
        }
        Log("#%lu QueryProperty(%s, in %lu, out %lu) -> E_NOTIMPL", n_, GuidText(type).c_str(), in, out);
        return E_NOTIMPL;
    }
    STDMETHODIMP GetShadowConnection(IWRdsProtocolShadowConnection** pp) override
    {
        *pp = nullptr;
        Log("#%lu GetShadowConnection -> E_NOTIMPL", n_);
        return E_NOTIMPL;
    }
    STDMETHODIMP NotifyCommandProcessCreated(ULONG session) override
    {
        Log("#%lu NotifyCommandProcessCreated(session %lu)", n_, session);
        return S_OK;
    }

    // ---- display: termsrv creates SWD\REMOTEDISPLAYENUM\<hardware id>&SESSIONID_N for the session
    STDMETHODIMP GetHardwareId(WCHAR* id, DWORD count) override
    {
        wchar_t value[128] = L"RdpIdd_IndirectDisplay";
        DWORD size = sizeof(value);
        RegGetValueW(HKEY_LOCAL_MACHINE, kWinStationKey, L"SpikeIddHardwareId", RRF_RT_REG_SZ, nullptr, value, &size);
        wcsncpy_s(id, count, value, _TRUNCATE);
        Log("#%lu GetHardwareId -> %s", n_, Narrow(value).c_str());
        return S_OK;
    }
    STDMETHODIMP OnDriverLoad(ULONG session, HANDLE_PTR driver) override
    {
        Log("#%lu OnDriverLoad(session %lu, handle %p)", n_, session, (void*)driver);
        // Windows 10 hands over an open handle to the session's display driver instead of its
        // device path (the overload below, Windows 11). Send it the same connect, so the seat gets
        // its monitor without waiting for the compositor's layout (IOCTL_MSSD_SET_MONITORS).
        if (driver && (HANDLE)driver != INVALID_HANDLE_VALUE) {
            MSSD_CONNECT req = {};
            req.Size = sizeof(req);
            req.Width = RegDword(L"SpikeSeatWidth", 1920);
            req.Height = RegDword(L"SpikeSeatHeight", 1080);
            req.RefreshHz = 60;
            req.WidthMm = 527;
            req.HeightMm = 296;
            DWORD got = 0;
            const BOOL ok = DeviceIoControl((HANDLE)driver, IOCTL_MSSD_CONNECT, &req, sizeof(req), nullptr, 0, &got, nullptr);
            Log("#%lu   seat display (handle): connect %lux%lu -> %s (error %lu)", n_, req.Width, req.Height, ok ? "ok" : "failed",
                ok ? 0 : GetLastError());
        }
        return S_OK;
    }
    STDMETHODIMP OnDriverLoad(ULONG session, LPCWSTR deviceInstance) override
    {
        Log("#%lu OnDriverLoad(session %lu, %s)", n_, session, Narrow(deviceInstance).c_str());
        // The seat display driver sets the session's layout only when handed over now (as RdpIdd
        // does for rdpcorets): open its interface and send IOCTL_MSSD_CONNECT. Not for RdpIdd.
        if (deviceInstance && wcsstr(deviceInstance, L"MultiseatSeatDisplay")) {
            HANDLE h = CreateFileW(deviceInstance, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                Log("#%lu   seat display: cannot open it: error %lu", n_, GetLastError());
            } else {
                MSSD_CONNECT req = {};
                req.Size = sizeof(req);
                req.Width = RegDword(L"SpikeSeatWidth", 1920);
                req.Height = RegDword(L"SpikeSeatHeight", 1080);
                req.RefreshHz = 60;
                req.WidthMm = 527;
                req.HeightMm = 296;
                DWORD got = 0;
                const BOOL ok = DeviceIoControl(h, IOCTL_MSSD_CONNECT, &req, sizeof(req), nullptr, 0, &got, nullptr);
                Log("#%lu   seat display: connect %lux%lu -> %s (error %lu)", n_, req.Width, req.Height, ok ? "ok" : "failed", ok ? 0 : GetLastError());
                // Keep the handle for the session, like rdpcorets does with RdpIdd's: test whether
                // closing it is what fails the adapter.
                if (RegDword(L"SpikeKeepDisplayHandle", 1)) {
                    CloseDisplay();
                    display_ = h;
                } else {
                    CloseHandle(h);
                }
            }
        }
        return S_OK;
    }
    STDMETHODIMP OnDriverUnload(ULONG session) override
    {
        Log("#%lu OnDriverUnload(session %lu)", n_, session);
        CloseDisplay();
        return S_OK;
    }
    void CloseDisplay()
    {
        if (display_ != INVALID_HANDLE_VALUE) { CloseHandle(display_); display_ = INVALID_HANDLE_VALUE; }
    }
    STDMETHODIMP EnableWddmIdd(BOOL enabled) override { Log("#%lu EnableWddmIdd(%d)", n_, enabled); return S_OK; }

private:
    ULONG n_;
    HANDLE display_ = INVALID_HANDLE_VALUE;
};

// ------------------------------------------------------------------ listener
class Listener final : public ComObject<Listener, IWRdsProtocolListener> {
public:
    static constexpr const char* kName = "Listener";
    explicit Listener(const wchar_t* name) : name_(name ? name : L"") { Log("Listener '%s' created", Narrow(name).c_str()); }
    ~Listener() override
    {
        StopListen();
        Log("Listener destroyed");
    }

    STDMETHODIMP GetSettings(WRDS_LISTENER_SETTING_LEVEL level, PWRDS_LISTENER_SETTINGS s) override
    {
        Log("Listener::GetSettings(level %d)", (int)level);
        ZeroMemory(s, sizeof(*s));
        s->WRdsListenerSettingLevel = WRDS_LISTENER_SETTING_LEVEL_1;
        s->WRdsListenerSetting.WRdsListenerSettings1.MaxProtocolListenerConnectionCount = ULONG_MAX;
        ListenerSecurity(s->WRdsListenerSetting.WRdsListenerSettings1);
        return S_OK;
    }
    STDMETHODIMP StartListen(IWRdsProtocolListenerCallback* cb) override
    {
        Log("Listener::StartListen: waiting for Global\\MultiseatProtocolConnect / ...Disconnect");
        cb->AddRef();
        callback_ = cb;
        // SYSTEM and Administrators may signal.
        SECURITY_ATTRIBUTES sa{ sizeof(sa) };
        ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;NS)", SDDL_REVISION_1,
                                                             &sa.lpSecurityDescriptor, nullptr);
        connectEvent_ = CreateEventW(&sa, FALSE, FALSE, L"Global\\MultiseatProtocolConnect");
        disconnectEvent_ = CreateEventW(&sa, FALSE, FALSE, L"Global\\MultiseatProtocolDisconnect");
        LocalFree(sa.lpSecurityDescriptor);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvent_ || !disconnectEvent_) Log("  cannot create trigger events: error %lu", GetLastError());
        AddRef(); // held by the thread
        thread_ = CreateThread(nullptr, 0, [](void* p) -> DWORD { static_cast<Listener*>(p)->Run(); static_cast<Listener*>(p)->Release(); return 0; },
                               this, 0, nullptr);
        AddRef(); // held by the control thread
        controlThread_ = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            static_cast<Listener*>(p)->ControlLoop();
            static_cast<Listener*>(p)->Release();
            return 0;
        }, this, 0, nullptr);
        return S_OK;
    }
    STDMETHODIMP StopListen() override
    {
        if (!stop_) return S_OK;
        Log("Listener::StopListen");
        SetEvent(stop_);
        if (thread_ && GetThreadId(thread_) != GetCurrentThreadId()) WaitForSingleObject(thread_, 5000);
        if (controlThread_ && GetThreadId(controlThread_) != GetCurrentThreadId()) WaitForSingleObject(controlThread_, 5000);
        if (controlThread_) CloseHandle(controlThread_);
        controlThread_ = nullptr;
        CloseHandle(thread_);
        CloseHandle(stop_);
        CloseHandle(connectEvent_);
        CloseHandle(disconnectEvent_);
        thread_ = stop_ = connectEvent_ = disconnectEvent_ = nullptr;
        if (callback_) { callback_->Release(); callback_ = nullptr; }
        return S_OK;
    }

private:
    // Raise one connection: termsrv creates a session and signs the account in. seat < 0: spike
    // trigger (credentials from spike.ps1 setcred, seat from SpikeSeat).
    void Raise(int seat, const std::wstring& user, const std::wstring& domain, const std::wstring& password)
    {
        std::lock_guard<std::mutex> lock(raiseMu_);
        if (!callback_) return;
        auto* conn = new Connection(++count_);
        if (seat >= 0) conn->SetSeat(seat, user, domain, password);
        WRDS_CONNECTION_SETTINGS settings{};
        settings.WRdsConnectionSettingLevel = WRDS_CONNECTION_SETTING_LEVEL_1;
        {
            auto& c = settings.WRdsConnectionSetting.WRdsConnectionSettings1;
            c.fMouse = TRUE;
            c.fEnableWindowsKey = TRUE;
            c.ColorDepth = 32;
            c.HRes = (USHORT)RegDword(L"SpikeSeatWidth", 1920);
            c.VRes = (USHORT)RegDword(L"SpikeSeatHeight", 1080);
            c.KeyboardLayout = 0x409;
            c.ProtocolType = (USHORT)RegDword(L"SpikeProtocolType", WTS_PROTOCOL_TYPE_RDP);
            wcsncpy_s(c.ProtocolName, L"MSEAT", _TRUNCATE);
            wcsncpy_s(c.ClientName, L"MULTISEAT-SEAT", _TRUNCATE);
            c.WRdsListenerSettings.WRdsListenerSettingLevel = WRDS_LISTENER_SETTING_LEVEL_1;
            c.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1.MaxProtocolListenerConnectionCount = ULONG_MAX;
            ListenerSecurity(c.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1);
        }
        IWRdsProtocolConnectionCallback* cb = nullptr;
        Log("Raising connection #%lu (seat %d): OnConnected...", count_, seat + 1);
        HRESULT hr = callback_->OnConnected(conn, &settings, &cb);
        Log("OnConnected -> 0x%08lx, callback %p", hr, (void*)cb);
        if (SUCCEEDED(hr) && cb) {
            conn->callback = cb;
            hr = cb->OnReady();
            Log("OnReady -> 0x%08lx", hr);
            if (last_) last_->Release();
            last_ = conn;
        } else {
            if (seat >= 0) Connection::SendSeatEvent(seat, 0, multiseat::SeatSessionEventKind::Failed);
            conn->Release();
        }
    }

    // Spike triggers (named events).
    void Run()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED); // our thread calls back into termsrv
        for (;;) {
            HANDLE waits[3] = { stop_, connectEvent_, disconnectEvent_ };
            const DWORD w = WaitForMultipleObjects(3, waits, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0 + 1) {
                Raise(-1, L"", L"", L"");
            } else if (w == WAIT_OBJECT_0 + 2) {
                std::lock_guard<std::mutex> lock(raiseMu_);
                if (last_ && last_->callback) {
                    Log("Breaking the last connection: BrokenConnection...");
                    Log("BrokenConnection -> 0x%08lx", last_->callback->BrokenConnection(0, 0));
                }
            } else {
                break;
            }
        }
        std::lock_guard<std::mutex> lock(raiseMu_);
        if (last_) { last_->Release(); last_ = nullptr; }
        CoUninitialize();
    }

    // Control connection to MultiseatService: it sends StartSeatSession for seats to sign in.
    void ControlLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool reported = false;
        while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT) {
            DWORD err = 0;
            auto ch = multiseat::PipeChannel::Connect(multiseat::kServicePipeName, &err);
            if (!ch) {
                if (!reported) Log("Control: MultiseatService not reachable (error %lu); retrying", err);
                reported = true;
                WaitForSingleObject(stop_, 3000);
                continue;
            }
            multiseat::Writer hello(multiseat::MsgType::Hello);
            hello.u32(multiseat::kProtocolVersion);
            hello.u8((uint8_t)multiseat::ClientRole::Provider);
            hello.str("termsrv provider control");
            if (!ch->Write(hello.data())) continue;
            Log("Control: connected to MultiseatService");
            reported = false;
            std::string msg;
            while (ch->Read(msg, stop_)) {
                multiseat::Reader r(msg);
                if (r.type() != multiseat::MsgType::StartSeatSession) continue;
                const int seat = r.u8();
                const std::wstring user = Wide(r.str()), domain = Wide(r.str());
                std::string pw = r.str();
                std::wstring password = Wide(pw);
                SecureZeroMemory(pw.data(), pw.size());
                SecureZeroMemory(msg.data(), msg.size());
                if (r.good()) {
                    if (user.empty()) Log("Control: seat %d connection without sign-in (its session is put back onto it)", seat + 1);
                    else Log("Control: start seat %d session for %s\\%s", seat + 1, Narrow(domain.c_str()).c_str(), Narrow(user.c_str()).c_str());
                    Raise(seat, user, domain, password);
                }
                if (!password.empty()) SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
            }
            Log("Control: connection to MultiseatService closed");
        }
        CoUninitialize();
    }

    std::wstring name_;
    IWRdsProtocolListenerCallback* callback_ = nullptr;
    std::mutex raiseMu_;
    ULONG count_ = 0;
    Connection* last_ = nullptr;
    HANDLE controlThread_ = nullptr;
    HANDLE thread_ = nullptr, stop_ = nullptr, connectEvent_ = nullptr, disconnectEvent_ = nullptr;
};

// ------------------------------------------------------------------ manager
class Manager final : public ComObject<Manager, IWRdsProtocolManager> {
public:
    static constexpr const char* kName = "Manager";
    Manager() { Log("Manager created in pid %lu", GetCurrentProcessId()); }
    ~Manager() override { Log("Manager destroyed"); }

    STDMETHODIMP Initialize(IWRdsProtocolSettings*, PWRDS_SETTINGS) override { Log("Manager::Initialize"); return S_OK; }
    STDMETHODIMP CreateListener(WCHAR* name, IWRdsProtocolListener** out) override
    {
        Log("Manager::CreateListener(%s)", Narrow(name).c_str());
        *out = new Listener(name);
        return S_OK;
    }
    STDMETHODIMP NotifyServiceStateChange(WRDS_SERVICE_STATE* st) override
    {
        Log("Manager::NotifyServiceStateChange(service %d, drain %d)", st ? (int)st->RcmServiceState : -1, st ? (int)st->RcmDrainState : -1);
        return S_OK;
    }
    STDMETHODIMP NotifySessionOfServiceStart(WRDS_SESSION_ID* s) override
    {
        Log("Manager::NotifySessionOfServiceStart(session %lu)", s ? s->SessionId : ~0ul);
        return S_OK;
    }
    STDMETHODIMP NotifySessionOfServiceStop(WRDS_SESSION_ID* s) override
    {
        Log("Manager::NotifySessionOfServiceStop(session %lu)", s ? s->SessionId : ~0ul);
        return S_OK;
    }
    STDMETHODIMP NotifySessionStateChange(WRDS_SESSION_ID* s, ULONG event) override
    {
        Log("Manager::NotifySessionStateChange(session %lu, event %lu)", s ? s->SessionId : ~0ul, event);
        return S_OK;
    }
    STDMETHODIMP NotifySettingsChange(PWRDS_SETTINGS) override { Log("Manager::NotifySettingsChange"); return S_OK; }
    STDMETHODIMP Uninitialize() override { Log("Manager::Uninitialize"); return S_OK; }
};

// ================================================================== RDP shim
// Registered as RDP-Tcp's LoadableProtocol_Object in place of rdpcorets'
// UMRDPProtocolManager: wraps the real provider, forwards everything, and logs
// what RDP hands termsrv (above all the input handles, as kernel object names).

// {B56D28E7-BFA0-4E55-B5E1-2525FD26DBC9}
static const CLSID CLSID_MultiseatRdpShim = { 0xb56d28e7, 0xbfa0, 0x4e55, { 0xb5, 0xe1, 0x25, 0x25, 0xfd, 0x26, 0xdb, 0xc9 } };
// UMRDPProtocolManager (rdpcorets.dll)
static const CLSID CLSID_UMRDPProtocolManager = { 0x5828227c, 0x20cf, 0x4408, { 0xb7, 0x3f, 0x73, 0xab, 0x70, 0xb8, 0x84, 0x9f } };

// "type name, granted access" for any handle in this process.
static std::string HandleInfo(HANDLE_PTR hp)
{
    const HANDLE h = (HANDLE)hp;
    if (!h) return "null";
    using NtQueryObjectFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    static auto query = (NtQueryObjectFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject");
    char result[700];
    struct { ULONG Attributes; ACCESS_MASK GrantedAccess; ULONG HandleCount, PointerCount, Reserved[10]; } basic{};
    query(h, 0 /*ObjectBasicInformation*/, &basic, sizeof(basic), nullptr);
    alignas(8) BYTE typeBuf[1024] = {};
    std::string type = "?";
    if (query(h, 2 /*ObjectTypeInformation*/, typeBuf, sizeof(typeBuf), nullptr) >= 0) {
        auto* us = (UNICODE_STRING*)typeBuf;
        type = Narrow(std::wstring(us->Buffer, us->Length / 2).c_str());
    }
    // Name queries on some file objects (pipes) can block: ask on a helper thread.
    struct Ctx { HANDLE h; NtQueryObjectFn q; alignas(8) BYTE buf[2048]; LONG st; } *ctx = new Ctx{ h, query, {}, -1 };
    HANDLE t = CreateThread(nullptr, 0, [](void* p) -> DWORD { auto* c = (Ctx*)p; c->st = c->q(c->h, 1 /*ObjectNameInformation*/, c->buf, sizeof(c->buf), nullptr); return 0; },
                            ctx, 0, nullptr);
    std::string name = "(name query timed out)";
    if (t && WaitForSingleObject(t, 1000) == WAIT_OBJECT_0) {
        auto* us = (UNICODE_STRING*)ctx->buf;
        name = ctx->st >= 0 ? (us->Length ? Narrow(std::wstring(us->Buffer, us->Length / 2).c_str()) : std::string("(unnamed)")) : "(name query failed)";
        delete ctx;
    } // else: leak the context; the thread may still write to it
    if (t) CloseHandle(t);
    snprintf(result, sizeof(result), "%p %s '%s' access 0x%lx", (void*)h, type.c_str(), name.c_str(), basic.GrantedAccess);
    return result;
}

template <class Iface>
class Shim : public Iface {
public:
    explicit Shim(Iface* inner, const char* name) : inner_(inner), name_(name) { ++g_objects; }
    virtual ~Shim() { inner_->Release(); --g_objects; }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override
    {
        const ULONG r = --refs_;
        if (!r) delete this;
        return r;
    }
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, __uuidof(Iface))) {
            *out = static_cast<Iface*>(this);
            AddRef();
            return S_OK;
        }
        // Everything else goes to the real object (termsrv then talks to it directly).
        const HRESULT hr = inner_->QueryInterface(iid, out);
        Log("[rdp] %s::QueryInterface(%s) -> 0x%08lx (forwarded)", name_, IidName(iid).c_str(), hr);
        return hr;
    }

protected:
    Iface* inner_;
    const char* name_;
    std::atomic<ULONG> refs_{ 1 };
};

#define FWD(call, fmt, ...)                                                  \
    do {                                                                     \
        const HRESULT hr_ = inner_->call;                                    \
        Log("[rdp] #%lu " fmt " -> 0x%08lx", n_, ##__VA_ARGS__, hr_);         \
        return hr_;                                                          \
    } while (0)

class ShimConnection final : public Shim<IWRdsProtocolConnection> {
public:
    ShimConnection(IWRdsProtocolConnection* inner, ULONG n) : Shim(inner, "Connection"), n_(n) {}

    STDMETHODIMP GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector** pp) override { FWD(GetLogonErrorRedirector(pp), "GetLogonErrorRedirector"); }
    STDMETHODIMP AcceptConnection() override { FWD(AcceptConnection(), "AcceptConnection"); }
    STDMETHODIMP GetClientData(WRDS_CLIENT_DATA* d) override
    {
        const HRESULT hr = inner_->GetClientData(d);
        Log("[rdp] #%lu GetClientData -> 0x%08lx: protocol type %u name '%s', %ux%u %u bpp, autologon %d, keyboard layout 0x%lx type %lu, fMouse %d, perf 0x%lx",
            n_, hr, d->ProtocolType, Narrow(d->ProtocolName).c_str(), d->HRes, d->VRes, d->ColorDepth, d->fInheritAutoLogon, d->KeyboardLayout,
            d->KeyboardType, d->fMouse, d->PerformanceFlags);
        return hr;
    }
    STDMETHODIMP GetClientMonitorData(UINT* count, UINT* primary) override
    {
        const HRESULT hr = inner_->GetClientMonitorData(count, primary);
        Log("[rdp] #%lu GetClientMonitorData -> 0x%08lx: %u monitors, primary %u", n_, hr, *count, *primary);
        return hr;
    }
    STDMETHODIMP GetUserCredentials(WRDS_USER_CREDENTIAL* c) override
    {
        const HRESULT hr = inner_->GetUserCredentials(c);
        Log("[rdp] #%lu GetUserCredentials -> 0x%08lx (user '%s', password not logged)", n_, hr, SUCCEEDED(hr) ? Narrow(c->UserName).c_str() : "");
        return hr;
    }
    STDMETHODIMP GetLicenseConnection(IWRdsProtocolLicenseConnection** pp) override { FWD(GetLicenseConnection(pp), "GetLicenseConnection"); }
    STDMETHODIMP AuthenticateClientToSession(WRDS_SESSION_ID* s) override { FWD(AuthenticateClientToSession(s), "AuthenticateClientToSession(session %lu)", s->SessionId); }
    STDMETHODIMP NotifySessionId(WRDS_SESSION_ID* s, HANDLE_PTR h) override
    {
        Log("[rdp] #%lu NotifySessionId(session %lu, handle %s)", n_, s->SessionId, HandleInfo(h).c_str());
        FWD(NotifySessionId(s, h), "NotifySessionId");
    }
    STDMETHODIMP GetInputHandles(HANDLE_PTR* kbd, HANDLE_PTR* mouse, HANDLE_PTR* beep) override
    {
        const HRESULT hr = inner_->GetInputHandles(kbd, mouse, beep);
        Log("[rdp] #%lu GetInputHandles -> 0x%08lx", n_, hr);
        Log("[rdp]     keyboard: %s", HandleInfo(*kbd).c_str());
        Log("[rdp]     mouse:    %s", HandleInfo(*mouse).c_str());
        Log("[rdp]     beep:     %s", HandleInfo(*beep).c_str());
        return hr;
    }
    STDMETHODIMP GetVideoHandle(HANDLE_PTR* video) override
    {
        const HRESULT hr = inner_->GetVideoHandle(video);
        Log("[rdp] #%lu GetVideoHandle -> 0x%08lx: %s", n_, hr, HandleInfo(*video).c_str());
        return hr;
    }
    STDMETHODIMP ConnectNotify(ULONG session) override { FWD(ConnectNotify(session), "ConnectNotify(session %lu)", session); }
    STDMETHODIMP IsUserAllowedToLogon(ULONG session, HANDLE_PTR token, WCHAR* domain, WCHAR* user) override
    {
        FWD(IsUserAllowedToLogon(session, token, domain, user), "IsUserAllowedToLogon(session %lu, %s\\%s)", session, Narrow(domain).c_str(), Narrow(user).c_str());
    }
    STDMETHODIMP SessionArbitrationEnumeration(HANDLE_PTR token, BOOL single, ULONG* ids, ULONG* count) override
    {
        const ULONG capacity = count ? *count : 0;
        const HRESULT hr = inner_->SessionArbitrationEnumeration(token, single, ids, count);
        std::string list;
        for (ULONG i = 0; SUCCEEDED(hr) && ids && count && i < *count && i < capacity; ++i) list += " " + std::to_string(ids[i]);
        Log("[rdp] #%lu SessionArbitrationEnumeration(single %d, capacity %lu) -> 0x%08lx: count %lu [%s ]", n_, single, capacity, hr, count ? *count : 0, list.c_str());
        return hr;
    }
    STDMETHODIMP LogonNotify(HANDLE_PTR token, WCHAR* user, WCHAR* domain, WRDS_SESSION_ID* s, PWRDS_CONNECTION_SETTINGS cs) override
    {
        FWD(LogonNotify(token, user, domain, s, cs), "LogonNotify(%s\\%s, session %lu)", Narrow(domain).c_str(), Narrow(user).c_str(), s ? s->SessionId : ~0ul);
    }
    STDMETHODIMP PreDisconnect(ULONG reason) override { FWD(PreDisconnect(reason), "PreDisconnect(%lu)", reason); }
    STDMETHODIMP DisconnectNotify() override { FWD(DisconnectNotify(), "DisconnectNotify"); }
    STDMETHODIMP Close() override { FWD(Close(), "Close"); }
    STDMETHODIMP GetProtocolStatus(WRDS_PROTOCOL_STATUS* st) override { return inner_->GetProtocolStatus(st); }
    STDMETHODIMP GetLastInputTime(ULONG64* t) override { return inner_->GetLastInputTime(t); }
    STDMETHODIMP SetErrorInfo(ULONG err) override { FWD(SetErrorInfo(err), "SetErrorInfo(%lu)", err); }
    STDMETHODIMP CreateVirtualChannel(CHAR* name, BOOL isStatic, ULONG prio, ULONG_PTR* ch) override
    {
        const HRESULT hr = inner_->CreateVirtualChannel(name, isStatic, prio, ch);
        Log("[rdp] #%lu CreateVirtualChannel(%s, static %d, prio %lu) -> 0x%08lx: %s", n_, name ? name : "", isStatic, prio, hr,
            SUCCEEDED(hr) ? HandleInfo(*ch).c_str() : "-");
        // SpikeRelayLog=1: put a logging relay between RDP's channel pipe and the session for the
        // device redirection and audio channels, to see the bytes both ways.
        if (SUCCEEDED(hr) && name && RegDword(L"SpikeRelayLog", 0) &&
            (_stricmp(name, "RDPDR") == 0 || _stricmp(name, "AUDIO_PLAYBACK_DVC") == 0 || _stricmp(name, "AUDIO_PLAYBACK_LOSSY_DVC") == 0 ||
             _stricmp(name, "RDPSND") == 0)) {
            HANDLE relayed = Relay((HANDLE)*ch, name);
            if (relayed) *ch = (ULONG_PTR)relayed;
        }
        return hr;
    }

    // Returns a new handle for the session; a thread pair copies between it and RDP's handle,
    // logging the first messages of each direction.
    static HANDLE Relay(HANDLE rdp, const char* channel)
    {
        // Named like Remote Desktop's own channel pipes (TSVCPIPE-<guid>): the session's audio
        // path may only accept those.
        GUID g;
        CoCreateGuid(&g);
        wchar_t pname[96];
        swprintf_s(pname, LR"(\\.\pipe\TSVCPIPE-%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x)", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
                   g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        HANDLE server = CreateNamedPipeW(pname, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr);
        if (server == INVALID_HANDLE_VALUE) return nullptr;
        HANDLE client = CreateFileW(pname, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (client == INVALID_HANDLE_VALUE) { CloseHandle(server); return nullptr; }
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(client, &mode, nullptr, nullptr);
        struct Dir { HANDLE from, to; std::string label; };
        auto pump = [](Dir d) {
            std::vector<unsigned char> buf(256 * 1024);
            HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr), wev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            int logged = 0;
            for (;;) {
                OVERLAPPED ov{};
                ov.hEvent = ev;
                ResetEvent(ev);
                DWORD got = 0;
                BOOL ok = ReadFile(d.from, buf.data(), (DWORD)buf.size(), &got, &ov);
                if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(d.from, &ov, &got, TRUE);
                if (!ok && GetLastError() != ERROR_MORE_DATA) { Log("[relay] %s: closed (%lu)", d.label.c_str(), GetLastError()); break; }
                if (logged < 12) {
                    ++logged;
                    char hex[200] = {};
                    for (DWORD i = 0; i < got && i < 48; ++i) snprintf(hex + i * 3, 4, "%02x ", buf[i]);
                    Log("[relay] %s: %lu bytes: %s", d.label.c_str(), got, hex);
                }
                OVERLAPPED wo{};
                wo.hEvent = wev;
                ResetEvent(wev);
                DWORD wrote = 0;
                BOOL wok = WriteFile(d.to, buf.data(), got, &wrote, &wo);
                if (!wok && GetLastError() == ERROR_IO_PENDING) wok = GetOverlappedResult(d.to, &wo, &wrote, TRUE);
                if (!wok) { Log("[relay] %s: write failed (%lu)", d.label.c_str(), GetLastError()); break; }
            }
            CloseHandle(ev);
            CloseHandle(wev);
        };
        std::thread(pump, Dir{ server, rdp, std::string(channel) + " session->rdp" }).detach();
        std::thread(pump, Dir{ rdp, server, std::string(channel) + " rdp->session" }).detach();
        return client;
    }
    STDMETHODIMP QueryProperty(GUID type, ULONG in, ULONG out, PWRDS_PROPERTY_VALUE pin, PWRDS_PROPERTY_VALUE pout) override
    {
        const HRESULT hr = inner_->QueryProperty(type, in, out, pin, pout);
        std::string value;
        if (SUCCEEDED(hr) && pout && out)
            for (ULONG i = 0; i < out; ++i) {
                char b[160];
                const auto& v = pout[i];
                if (v.Type == WTS_VALUE_TYPE_ULONG) snprintf(b, sizeof(b), " ulong %lu", v.u.ulVal);
                else if (v.Type == WTS_VALUE_TYPE_STRING) snprintf(b, sizeof(b), " string '%s'", Narrow(v.u.strVal.pstrVal).c_str());
                else if (v.Type == WTS_VALUE_TYPE_GUID) snprintf(b, sizeof(b), " guid %s", GuidText(v.u.guidVal).c_str());
                else snprintf(b, sizeof(b), " type %u", v.Type);
                value += b;
            }
        Log("[rdp] #%lu QueryProperty(%s, in %lu, out %lu) -> 0x%08lx%s", n_, GuidText(type).c_str(), in, out, hr, value.c_str());
        return hr;
    }
    STDMETHODIMP GetShadowConnection(IWRdsProtocolShadowConnection** pp) override { FWD(GetShadowConnection(pp), "GetShadowConnection"); }
    STDMETHODIMP NotifyCommandProcessCreated(ULONG session) override { FWD(NotifyCommandProcessCreated(session), "NotifyCommandProcessCreated(%lu)", session); }

private:
    ULONG n_;
};

class ShimListenerCallback final : public Shim<IWRdsProtocolListenerCallback> {
public:
    explicit ShimListenerCallback(IWRdsProtocolListenerCallback* inner) : Shim(inner, "ListenerCallback") {}
    STDMETHODIMP OnConnected(IWRdsProtocolConnection* conn, PWRDS_CONNECTION_SETTINGS s, IWRdsProtocolConnectionCallback** cb) override
    {
        static std::atomic<ULONG> count{ 0 };
        const ULONG n = ++count;
        conn->AddRef();
        auto* shim = new ShimConnection(conn, n);
        const auto& c = s->WRdsConnectionSetting.WRdsConnectionSettings1;
        Log("[rdp] #%lu OnConnected: level %d, protocol type %u '%s', %ux%u, client '%s' %s, listener SD %lu bytes", n,
            (int)s->WRdsConnectionSettingLevel, c.ProtocolType, Narrow(c.ProtocolName).c_str(), c.HRes, c.VRes, Narrow(c.ClientName).c_str(),
            Narrow(c.ClientAddress).c_str(), c.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1.SecurityDescriptorSize);
        const HRESULT hr = inner_->OnConnected(shim, s, cb);
        Log("[rdp] #%lu OnConnected -> 0x%08lx", n, hr);
        shim->Release();
        return hr;
    }
};

class ShimListener final : public Shim<IWRdsProtocolListener> {
public:
    explicit ShimListener(IWRdsProtocolListener* inner) : Shim(inner, "Listener") {}
    STDMETHODIMP GetSettings(WRDS_LISTENER_SETTING_LEVEL level, PWRDS_LISTENER_SETTINGS s) override
    {
        const HRESULT hr = inner_->GetSettings(level, s);
        Log("[rdp] Listener::GetSettings -> 0x%08lx: max %lu, SD %lu bytes", hr, s->WRdsListenerSetting.WRdsListenerSettings1.MaxProtocolListenerConnectionCount,
            s->WRdsListenerSetting.WRdsListenerSettings1.SecurityDescriptorSize);
        return hr;
    }
    STDMETHODIMP StartListen(IWRdsProtocolListenerCallback* cb) override
    {
        cb->AddRef();
        auto* shim = new ShimListenerCallback(cb);
        const HRESULT hr = inner_->StartListen(shim);
        Log("[rdp] Listener::StartListen -> 0x%08lx", hr);
        shim->Release();
        return hr;
    }
    STDMETHODIMP StopListen() override
    {
        const HRESULT hr = inner_->StopListen();
        Log("[rdp] Listener::StopListen -> 0x%08lx", hr);
        return hr;
    }
};

class ShimManager final : public Shim<IWRdsProtocolManager> {
public:
    explicit ShimManager(IWRdsProtocolManager* inner) : Shim(inner, "Manager") {}
    STDMETHODIMP Initialize(IWRdsProtocolSettings* s, PWRDS_SETTINGS ws) override
    {
        const HRESULT hr = inner_->Initialize(s, ws);
        Log("[rdp] Manager::Initialize -> 0x%08lx", hr);
        return hr;
    }
    STDMETHODIMP CreateListener(WCHAR* name, IWRdsProtocolListener** out) override
    {
        IWRdsProtocolListener* real = nullptr;
        const HRESULT hr = inner_->CreateListener(name, &real);
        Log("[rdp] Manager::CreateListener(%s) -> 0x%08lx", Narrow(name).c_str(), hr);
        *out = SUCCEEDED(hr) && real ? new ShimListener(real) : real;
        return hr;
    }
    STDMETHODIMP NotifyServiceStateChange(WRDS_SERVICE_STATE* st) override { return inner_->NotifyServiceStateChange(st); }
    STDMETHODIMP NotifySessionOfServiceStart(WRDS_SESSION_ID* s) override { return inner_->NotifySessionOfServiceStart(s); }
    STDMETHODIMP NotifySessionOfServiceStop(WRDS_SESSION_ID* s) override { return inner_->NotifySessionOfServiceStop(s); }
    STDMETHODIMP NotifySessionStateChange(WRDS_SESSION_ID* s, ULONG e) override
    {
        Log("[rdp] Manager::NotifySessionStateChange(session %lu, event %lu)", s ? s->SessionId : ~0ul, e);
        return inner_->NotifySessionStateChange(s, e);
    }
    STDMETHODIMP NotifySettingsChange(PWRDS_SETTINGS s) override { return inner_->NotifySettingsChange(s); }
    STDMETHODIMP Uninitialize() override
    {
        const HRESULT hr = inner_->Uninitialize();
        Log("[rdp] Manager::Uninitialize -> 0x%08lx", hr);
        return hr;
    }
};
#undef FWD

// ------------------------------------------------------------------ class factory / exports
class ShimFactory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_IClassFactory)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** out) override
    {
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        IWRdsProtocolManager* real = nullptr;
        const HRESULT hr = CoCreateInstance(CLSID_UMRDPProtocolManager, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWRdsProtocolManager), (void**)&real);
        Log("[rdp] shim: creating the real UMRDPProtocolManager -> 0x%08lx", hr);
        if (FAILED(hr)) return hr;
        auto* m = new ShimManager(real);
        const HRESULT qi = m->QueryInterface(iid, out);
        m->Release();
        return qi;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        lock ? ++g_locks : --g_locks;
        return S_OK;
    }
};
static ShimFactory g_shimFactory;

class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override
    {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_IClassFactory)) { *out = this; return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** out) override
    {
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Log("CreateInstance(%s)", IidName(iid).c_str());
        auto* m = new Manager();
        const HRESULT hr = m->QueryInterface(iid, out);
        m->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        lock ? ++g_locks : --g_locks;
        return S_OK;
    }
};
static Factory g_factory;

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out)
{
    if (IsEqualCLSID(clsid, CLSID_MultiseatRdpShim)) return g_shimFactory.QueryInterface(iid, out);
    if (!IsEqualCLSID(clsid, CLSID_MultiseatProtocolManager)) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(iid, out);
}

STDAPI DllCanUnloadNow() { return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE; }

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        Log("MultiseatProtocol.dll loaded into %s (pid %lu)", Narrow(exe).c_str(), GetCurrentProcessId());
    }
    return TRUE;
}
