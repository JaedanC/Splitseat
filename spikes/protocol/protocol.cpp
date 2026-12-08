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
// Install/trigger: spikes/protocol/spike.ps1.
#include <windows.h>
#include <sddl.h>
#include <wtsprotocol.h>
#include <wtsapi32.h>
#include <dpapi.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>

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
    ~Connection() override { Log("Connection #%lu destroyed", n_); }

    IWRdsProtocolConnectionCallback* callback = nullptr;

    STDMETHODIMP GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector** pp) override
    {
        *pp = nullptr;
        Log("#%lu GetLogonErrorRedirector -> S_OK (none)", n_);
        return S_OK;
    }
    STDMETHODIMP AcceptConnection() override { Log("#%lu AcceptConnection", n_); return S_OK; }
    STDMETHODIMP GetClientData(WRDS_CLIENT_DATA* d) override
    {
        Log("#%lu GetClientData", n_);
        ZeroMemory(d, sizeof(*d));
        d->fEnableWindowsKey = TRUE;
        // Stored seat credentials: auto-logon. None: the session shows LogonUI.
        d->fInheritAutoLogon = LoadCredential(d->UserName, d->Password);
        if (d->fInheritAutoLogon) wcsncpy_s(d->Domain, L".", _TRUNCATE);
        Log("#%lu   auto-logon: %s", n_, d->fInheritAutoLogon ? Narrow(d->UserName).c_str() : "no (no stored credentials)");
        d->fInheritInitialProgram = FALSE;
        d->fMouse = TRUE;
        d->ColorDepth = 32;              // WRDS uses bits per pixel here
        d->HRes = 1024;
        d->VRes = 768;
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
        if (!LoadCredential(c->UserName, c->Password)) {
            Log("#%lu GetUserCredentials -> E_NOTIMPL (no stored credentials)", n_);
            return E_NOTIMPL;
        }
        wcsncpy_s(c->Domain, L".", _TRUNCATE);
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
        return S_OK;
    }
    STDMETHODIMP GetInputHandles(HANDLE_PTR* kbd, HANDLE_PTR* mouse, HANDLE_PTR* beep) override
    {
        *kbd = *mouse = *beep = 0;
        Log("#%lu GetInputHandles -> none", n_);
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
        Log("#%lu SessionArbitrationEnumeration(singleSessionPerUser=%d, capacity %lu) -> 0 (always a new session)", n_, singlePerUser,
            count ? *count : 0);
        if (count) *count = 0;
        return S_OK;
    }
    STDMETHODIMP LogonNotify(HANDLE_PTR, WCHAR* user, WCHAR* domain, WRDS_SESSION_ID* s, PWRDS_CONNECTION_SETTINGS) override
    {
        Log("#%lu LogonNotify: %s\\%s signed in to session %lu", n_, Narrow(domain).c_str(), Narrow(user).c_str(), s ? s->SessionId : ~0ul);
        return S_OK;
    }
    STDMETHODIMP PreDisconnect(ULONG reason) override { Log("#%lu PreDisconnect(reason %lu)", n_, reason); return S_OK; }
    STDMETHODIMP DisconnectNotify() override { Log("#%lu DisconnectNotify", n_); return S_OK; }
    STDMETHODIMP Close() override
    {
        Log("#%lu Close", n_);
        if (callback) { callback->Release(); callback = nullptr; }
        return S_OK;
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
        Log("#%lu CreateVirtualChannel(%s, static=%d, priority %lu) -> E_NOTIMPL", n_, name ? name : "(null)", isStatic, prio);
        return E_NOTIMPL;
    }
    STDMETHODIMP QueryProperty(GUID type, ULONG in, ULONG out, PWRDS_PROPERTY_VALUE, PWRDS_PROPERTY_VALUE) override
    {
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
        return S_OK;
    }
    STDMETHODIMP OnDriverLoad(ULONG session, LPCWSTR deviceInstance) override
    {
        Log("#%lu OnDriverLoad(session %lu, %s)", n_, session, Narrow(deviceInstance).c_str());
        return S_OK;
    }
    STDMETHODIMP OnDriverUnload(ULONG session) override { Log("#%lu OnDriverUnload(session %lu)", n_, session); return S_OK; }
    STDMETHODIMP EnableWddmIdd(BOOL enabled) override { Log("#%lu EnableWddmIdd(%d)", n_, enabled); return S_OK; }

private:
    ULONG n_;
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
        return S_OK;
    }
    STDMETHODIMP StopListen() override
    {
        if (!stop_) return S_OK;
        Log("Listener::StopListen");
        SetEvent(stop_);
        if (thread_ && GetThreadId(thread_) != GetCurrentThreadId()) WaitForSingleObject(thread_, 5000);
        CloseHandle(thread_);
        CloseHandle(stop_);
        CloseHandle(connectEvent_);
        CloseHandle(disconnectEvent_);
        thread_ = stop_ = connectEvent_ = disconnectEvent_ = nullptr;
        if (callback_) { callback_->Release(); callback_ = nullptr; }
        return S_OK;
    }

private:
    void Run()
    {
        // termsrv calls into us from COM; our own thread joins the MTA to call back.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ULONG count = 0;
        Connection* last = nullptr;
        for (;;) {
            HANDLE waits[3] = { stop_, connectEvent_, disconnectEvent_ };
            const DWORD w = WaitForMultipleObjects(3, waits, FALSE, INFINITE);
            if (w == WAIT_OBJECT_0 + 1) {
                auto* conn = new Connection(++count);
                WRDS_CONNECTION_SETTINGS settings{};
                settings.WRdsConnectionSettingLevel = WRDS_CONNECTION_SETTING_LEVEL_1;
                {
                    auto& c = settings.WRdsConnectionSetting.WRdsConnectionSettings1;
                    c.fMouse = TRUE;
                    c.fEnableWindowsKey = TRUE;
                    c.ColorDepth = 32;
                    c.HRes = 1024;
                    c.VRes = 768;
                    c.KeyboardLayout = 0x409;
                    c.ProtocolType = (USHORT)RegDword(L"SpikeProtocolType", WTS_PROTOCOL_TYPE_RDP);
                    wcsncpy_s(c.ProtocolName, L"MSEAT", _TRUNCATE);
                    wcsncpy_s(c.ClientName, L"MULTISEAT-SEAT", _TRUNCATE);
                    c.WRdsListenerSettings.WRdsListenerSettingLevel = WRDS_LISTENER_SETTING_LEVEL_1;
                    c.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1.MaxProtocolListenerConnectionCount = ULONG_MAX;
                    ListenerSecurity(c.WRdsListenerSettings.WRdsListenerSetting.WRdsListenerSettings1);
                }
                IWRdsProtocolConnectionCallback* cb = nullptr;
                Log("Raising connection #%lu: OnConnected...", count);
                HRESULT hr = callback_->OnConnected(conn, &settings, &cb);
                Log("OnConnected -> 0x%08lx, callback %p", hr, (void*)cb);
                if (SUCCEEDED(hr) && cb) {
                    conn->callback = cb;
                    ULONG id = 0;
                    if (SUCCEEDED(cb->GetConnectionId(&id))) Log("  connection id %lu", id);
                    hr = cb->OnReady();
                    Log("OnReady -> 0x%08lx", hr);
                    if (last) last->Release();
                    last = conn;
                } else {
                    conn->Release();
                }
            } else if (w == WAIT_OBJECT_0 + 2) {
                if (last && last->callback) {
                    Log("Breaking the last connection: BrokenConnection...");
                    const HRESULT hr = last->callback->BrokenConnection(0, 0);
                    Log("BrokenConnection -> 0x%08lx", hr);
                }
            } else {
                break;
            }
        }
        if (last) last->Release();
        CoUninitialize();
    }

    std::wstring name_;
    IWRdsProtocolListenerCallback* callback_ = nullptr;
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

// ------------------------------------------------------------------ class factory / exports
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
