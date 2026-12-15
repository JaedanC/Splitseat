// Splitseat credential provider (MultiseatCredProv.dll, loaded by LogonUI in every session).
//
// Why: client Windows lets a seat sign in only while no other session is active, so Splitseat
// disconnects seats for a moment while another seat signs in, and puts them back by moving each
// one onto a new connection (service/src/server.cpp, ReconnectSeatTo). A session put back that
// way comes back to its lock screen. This provider unlocks it with the seat's stored password,
// but only when the service says it has just put that very seat back: a seat locked by its
// player (Win+L), and every other session (the Desktop included), stays as Windows has it.
//
// How: in the unlock scenario, a background thread asks the service (SeatUnlock, protocol.h)
// about this session about once a second: "not a seat" ends it, "wait" keeps asking, "now"
// brings the user name and password. Then it tells LogonUI that credentials changed, and offers
// one auto-logon credential that serializes them as a KERB_INTERACTIVE_UNLOCK_LOGON.
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#define SECURITY_WIN32
#include <security.h>
#include <ntsecapi.h>
#include <credentialprovider.h>

#include <multiseat/pipe.h>
#include <multiseat/protocol.h>
#include <multiseat/wire.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

// {D46EDE29-B0E3-4325-A4C8-AF512BDA797A}
static const CLSID CLSID_SplitseatCredProv = { 0xd46ede29, 0xb0e3, 0x4325, { 0xa4, 0xc8, 0xaf, 0x51, 0x2b, 0xda, 0x79, 0x7a } };

static std::atomic<long> g_objects{ 0 }, g_locks{ 0 };
static HMODULE g_module;

static void Log(const char* fmt, ...)
{
    char line[512];
    SYSTEMTIME t;
    GetLocalTime(&t);
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    int n = snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d.%03d  [session %lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                     t.wSecond, t.wMilliseconds, session);
    va_list a;
    va_start(a, fmt);
    n += vsnprintf(line + n, sizeof(line) - n - 2, fmt, a);
    va_end(a);
    if (n > (int)sizeof(line) - 2) n = (int)sizeof(line) - 2;
    line[n++] = '\r';
    line[n++] = '\n';
    HANDLE f = CreateFileW(LR"(C:\ProgramData\Multiseat\logs\credprov.log)", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(f, line, (DWORD)n, &w, nullptr);
    CloseHandle(f);
}

static std::wstring Wide(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static void Wipe(std::wstring& s)
{
    if (!s.empty()) SecureZeroMemory(s.data(), s.size() * sizeof(wchar_t));
    s.clear();
}

static HRESULT DupString(const wchar_t* s, wchar_t** out)
{
    const size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);
    *out = (wchar_t*)CoTaskMemAlloc(bytes);
    if (!*out) return E_OUTOFMEMORY;
    memcpy(*out, s, bytes);
    return S_OK;
}

// Asks the service about this session. 0 = not a seat (stop asking), 1 = wait, 2 = now (with the
// account), -1 = the service did not answer.
static int AskService(DWORD session, HANDLE cancel, std::wstring& user, std::wstring& domain, std::wstring& password)
{
    DWORD err = 0;
    auto ch = multiseat::PipeChannel::Connect(multiseat::kServicePipeName, &err);
    if (!ch) return -1;
    multiseat::Writer hello(multiseat::MsgType::Hello);
    hello.u32(multiseat::kProtocolVersion);
    hello.u8((uint8_t)multiseat::ClientRole::Tool);
    hello.str("credential provider");
    multiseat::Writer ask(multiseat::MsgType::SeatUnlock);
    ask.u32(session);
    if (!ch->Write(hello.data()) || !ch->Write(ask.data())) return -1;
    std::string msg;
    for (int i = 0; i < 4; ++i) { // the Welcome comes first
        if (!ch->Read(msg, cancel, 3000)) return -1;
        multiseat::Reader r(msg);
        if (r.type() != multiseat::MsgType::SeatUnlockReply) continue;
        const int state = r.u8();
        std::string u = r.str(), d = r.str(), p = r.str();
        user = Wide(u);
        domain = Wide(d);
        password = Wide(p);
        SecureZeroMemory(p.data(), p.size());
        SecureZeroMemory(msg.data(), msg.size());
        return r.good() ? state : -1;
    }
    return -1;
}

// ------------------------------------------------------------------ the credential
class Credential final : public ICredentialProviderCredential {
public:
    Credential(std::wstring user, std::wstring domain, std::wstring password)
        : user_(std::move(user)), domain_(std::move(domain)), password_(std::move(password))
    {
        ++g_objects;
    }
    ~Credential()
    {
        Wipe(password_);
        --g_objects;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (riid == IID_IUnknown || riid == IID_ICredentialProviderCredential) {
            *ppv = static_cast<ICredentialProviderCredential*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const LONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }

    // ICredentialProviderCredential
    STDMETHODIMP Advise(ICredentialProviderCredentialEvents*) override { return S_OK; }
    STDMETHODIMP UnAdvise() override { return S_OK; }
    STDMETHODIMP SetSelected(BOOL* autoLogon) override
    {
        *autoLogon = TRUE;
        return S_OK;
    }
    STDMETHODIMP SetDeselected() override { return S_OK; }
    STDMETHODIMP GetFieldState(DWORD id, CREDENTIAL_PROVIDER_FIELD_STATE* state, CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* interactive) override
    {
        if (id != 0) return E_INVALIDARG;
        *state = CPFS_DISPLAY_IN_BOTH;
        *interactive = CPFIS_NONE;
        return S_OK;
    }
    STDMETHODIMP GetStringValue(DWORD id, LPWSTR* value) override
    {
        if (id != 0) return E_INVALIDARG;
        return DupString(L"Splitseat: welcome back", value);
    }
    STDMETHODIMP GetBitmapValue(DWORD, HBITMAP*) override { return E_NOTIMPL; }
    STDMETHODIMP GetCheckboxValue(DWORD, BOOL*, LPWSTR*) override { return E_NOTIMPL; }
    STDMETHODIMP GetSubmitButtonValue(DWORD, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP GetComboBoxValueCount(DWORD, DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP GetComboBoxValueAt(DWORD, DWORD, LPWSTR*) override { return E_NOTIMPL; }
    STDMETHODIMP SetStringValue(DWORD, LPCWSTR) override { return E_NOTIMPL; }
    STDMETHODIMP SetCheckboxValue(DWORD, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override { return E_NOTIMPL; }
    STDMETHODIMP CommandLinkClicked(DWORD) override { return E_NOTIMPL; }

    // The seat's account as an unlock logon (KERB_INTERACTIVE_UNLOCK_LOGON, strings packed after
    // the structure, their Buffer fields offsets from its start), for the Negotiate package.
    STDMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* response, CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* cs,
                                  LPWSTR* statusText, CREDENTIAL_PROVIDER_STATUS_ICON* statusIcon) override
    {
        *response = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        if (statusText) *statusText = nullptr;
        if (statusIcon) *statusIcon = CPSI_NONE;
        ZeroMemory(cs, sizeof(*cs));

        std::wstring domain = domain_;
        if (domain.empty() || domain == L".") { // a local account: this PC's name
            wchar_t name[MAX_COMPUTERNAME_LENGTH + 1];
            DWORD len = ARRAYSIZE(name);
            if (GetComputerNameW(name, &len)) domain.assign(name, len);
        }
        const DWORD bytes = (DWORD)(sizeof(KERB_INTERACTIVE_UNLOCK_LOGON) + (domain.size() + user_.size() + password_.size()) * sizeof(wchar_t));
        BYTE* buf = (BYTE*)CoTaskMemAlloc(bytes);
        if (!buf) return E_OUTOFMEMORY;
        ZeroMemory(buf, bytes);
        auto* kiul = (KERB_INTERACTIVE_UNLOCK_LOGON*)buf;
        kiul->Logon.MessageType = KerbWorkstationUnlockLogon;
        BYTE* p = buf + sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
        auto put = [&](UNICODE_STRING& us, const std::wstring& s) {
            us.Length = us.MaximumLength = (USHORT)(s.size() * sizeof(wchar_t));
            us.Buffer = (PWSTR)(ULONG_PTR)(p - buf);
            memcpy(p, s.data(), us.Length);
            p += us.Length;
        };
        put(kiul->Logon.LogonDomainName, domain);
        put(kiul->Logon.UserName, user_);
        put(kiul->Logon.Password, password_);

        HANDLE lsa = nullptr;
        ULONG package = 0;
        NTSTATUS st = LsaConnectUntrusted(&lsa);
        if (st == STATUS_SUCCESS) {
            char negotiate[] = "Negotiate";
            LSA_STRING name{ (USHORT)strlen(negotiate), (USHORT)sizeof(negotiate), negotiate };
            st = LsaLookupAuthenticationPackage(lsa, &name, &package);
            LsaDeregisterLogonProcess(lsa);
        }
        if (st != STATUS_SUCCESS) {
            SecureZeroMemory(buf, bytes);
            CoTaskMemFree(buf);
            Log("no Negotiate package (0x%08lx)", (unsigned long)st);
            return HRESULT_FROM_NT(st);
        }
        cs->ulAuthenticationPackage = package;
        cs->clsidCredentialProvider = CLSID_SplitseatCredProv;
        cs->rgbSerialization = buf;
        cs->cbSerialization = bytes;
        *response = CPGSR_RETURN_CREDENTIAL_FINISHED;
        Log("unlocking for %ls\\%ls", domain.c_str(), user_.c_str());
        return S_OK;
    }
    STDMETHODIMP ReportResult(NTSTATUS status, NTSTATUS sub, LPWSTR* statusText, CREDENTIAL_PROVIDER_STATUS_ICON* statusIcon) override
    {
        if (statusText) *statusText = nullptr;
        if (statusIcon) *statusIcon = CPSI_NONE;
        Log("unlock result 0x%08lx / 0x%08lx", (unsigned long)status, (unsigned long)sub);
        return S_OK;
    }

private:
    LONG ref_ = 1;
    std::wstring user_, domain_, password_;
};

// ------------------------------------------------------------------ the provider
class Provider final : public ICredentialProvider {
public:
    Provider() { ++g_objects; }
    ~Provider()
    {
        SetEvent(stop_);
        if (thread_) {
            WaitForSingleObject(thread_, 10000);
            CloseHandle(thread_);
        }
        CloseHandle(stop_);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (events_) events_->Release();
            if (cred_) cred_->Release();
        }
        --g_objects;
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (riid == IID_IUnknown || riid == IID_ICredentialProvider) {
            *ppv = static_cast<ICredentialProvider*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override
    {
        const LONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return r;
    }

    // ICredentialProvider
    STDMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, DWORD) override
    {
        if (cpus != CPUS_UNLOCK_WORKSTATION) return E_NOTIMPL; // sign-in, change password...: not ours
        ProcessIdToSessionId(GetCurrentProcessId(), &session_);
        if (session_ == 0 || thread_) return S_OK;
        thread_ = CreateThread(nullptr, 0, &Provider::Watch, this, 0, nullptr);
        return S_OK;
    }
    STDMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*) override { return E_NOTIMPL; }
    STDMETHODIMP Advise(ICredentialProviderEvents* events, UINT_PTR context) override
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_) events_->Release();
        events_ = events;
        if (events_) events_->AddRef();
        context_ = context;
        return S_OK;
    }
    STDMETHODIMP UnAdvise() override
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (events_) events_->Release();
        events_ = nullptr;
        return S_OK;
    }
    STDMETHODIMP GetFieldDescriptorCount(DWORD* count) override
    {
        *count = 1;
        return S_OK;
    }
    STDMETHODIMP GetFieldDescriptorAt(DWORD index, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** out) override
    {
        if (index != 0 || !out) return E_INVALIDARG;
        auto* d = (CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*)CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR));
        if (!d) return E_OUTOFMEMORY;
        ZeroMemory(d, sizeof(*d));
        d->dwFieldID = 0;
        d->cpft = CPFT_LARGE_TEXT;
        const HRESULT hr = DupString(L"Splitseat", &d->pszLabel);
        if (FAILED(hr)) { CoTaskMemFree(d); return hr; }
        *out = d;
        return S_OK;
    }
    STDMETHODIMP GetCredentialCount(DWORD* count, DWORD* def, BOOL* autoLogon) override
    {
        std::lock_guard<std::mutex> lock(mu_);
        *count = cred_ ? 1 : 0;
        *def = cred_ ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
        *autoLogon = cred_ ? TRUE : FALSE;
        return S_OK;
    }
    STDMETHODIMP GetCredentialAt(DWORD index, ICredentialProviderCredential** out) override
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (index != 0 || !cred_ || !out) return E_INVALIDARG;
        cred_->AddRef();
        *out = cred_;
        return S_OK;
    }

private:
    static DWORD WINAPI Watch(void* self)
    {
        static_cast<Provider*>(self)->WatchLoop();
        return 0;
    }
    void WatchLoop()
    {
        bool reported = false;
        for (DWORD wait = 300;; wait = 1000) {
            if (WaitForSingleObject(stop_, wait) == WAIT_OBJECT_0) return;
            std::wstring user, domain, password;
            const int state = AskService(session_, stop_, user, domain, password);
            if (state == 0) return; // not a seat session (the Desktop, or Splitseat is off)
            if (state < 0) {
                if (!reported) Log("the Splitseat service does not answer; asking again");
                reported = true;
                wait = 4000;
                continue;
            }
            if (state == 1) continue;
            Log("the service put this seat back: unlocking it as %ls", user.c_str());
            ICredentialProviderEvents* events = nullptr;
            UINT_PTR context = 0;
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (cred_) cred_->Release();
                cred_ = new Credential(user, domain, password);
                events = events_;
                if (events) events->AddRef();
                context = context_;
            }
            Wipe(password);
            if (events) {
                events->CredentialsChanged(context); // LogonUI asks GetCredentialCount again
                events->Release();
            }
            return;
        }
    }

    LONG ref_ = 1;
    DWORD session_ = 0;
    HANDLE stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE thread_ = nullptr;
    std::mutex mu_;
    ICredentialProviderEvents* events_ = nullptr;
    UINT_PTR context_ = 0;
    Credential* cred_ = nullptr;
};

// ------------------------------------------------------------------ COM plumbing
class Factory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override
    {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; } // static
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override
    {
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* p = new (std::nothrow) Provider();
        if (!p) return E_OUTOFMEMORY;
        const HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override
    {
        if (lock) ++g_locks;
        else --g_locks;
        return S_OK;
    }
};
static Factory g_factory;

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv)
{
    *ppv = nullptr;
    if (clsid != CLSID_SplitseatCredProv) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

extern "C" HRESULT __stdcall DllCanUnloadNow()
{
    return g_objects == 0 && g_locks == 0 ? S_OK : S_FALSE;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void*)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
