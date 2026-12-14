// Per-seat network addresses: the WFP rules for the MultiseatNet callouts (see net_redirect.h).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>
#include <initguid.h> // instantiate the FWPM_* and MSNET_* GUIDs here
#include <fwpmu.h>
#include <iphlpapi.h>

#include <multiseat/net_redirect.h>
#include <multiseat/strings.h>

#include <cstdio>

namespace multiseat {

namespace {

wchar_t kName[] = L"Splitseat seat address";
wchar_t kDesc[] = L"Moves a seat's sockets onto the seat's own network address";

struct LayerCallout {
    const GUID* layer;
    const GUID* callout;
    wchar_t* name;
};
wchar_t kBind4[] = L"Splitseat seat address: bind (IPv4)";
wchar_t kBind6[] = L"Splitseat seat address: bind (IPv6 dual-stack)";
wchar_t kConn4[] = L"Splitseat seat address: connect (IPv4)";
wchar_t kConn6[] = L"Splitseat seat address: connect (IPv6 dual-stack)";
wchar_t kRel4[] = L"Splitseat seat address: socket closed (IPv4)";
wchar_t kRel6[] = L"Splitseat seat address: socket closed (IPv6 dual-stack)";
constexpr int kLayerCount = 6;
const LayerCallout kLayers[kLayerCount] = {
    { &FWPM_LAYER_ALE_BIND_REDIRECT_V4, &MSNET_CALLOUT_BIND_V4, kBind4 },
    { &FWPM_LAYER_ALE_BIND_REDIRECT_V6, &MSNET_CALLOUT_BIND_V6, kBind6 },
    { &FWPM_LAYER_ALE_CONNECT_REDIRECT_V4, &MSNET_CALLOUT_CONNECT_V4, kConn4 },
    { &FWPM_LAYER_ALE_CONNECT_REDIRECT_V6, &MSNET_CALLOUT_CONNECT_V6, kConn6 },
    { &FWPM_LAYER_ALE_RESOURCE_RELEASE_V4, &MSNET_CALLOUT_RELEASE_V4, kRel4 },
    { &FWPM_LAYER_ALE_RESOURCE_RELEASE_V6, &MSNET_CALLOUT_RELEASE_V6, kRel6 },
};

// Rolls the transaction back unless committed.
struct Transaction {
    HANDLE engine;
    bool open = false;
    explicit Transaction(HANDLE e) : engine(e) {}
    DWORD Begin() { const DWORD rc = FwpmTransactionBegin0(engine, 0); open = rc == ERROR_SUCCESS; return rc; }
    DWORD Commit() { const DWORD rc = FwpmTransactionCommit0(engine); open = false; return rc; }
    ~Transaction() { if (open) FwpmTransactionAbort0(engine); }
};

} // namespace

std::string WfpError(unsigned long code)
{
    char buf[512] = {};
    HMODULE fwp = GetModuleHandleW(L"fwpuclnt.dll");
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             fwp, code, 0, buf, sizeof(buf), nullptr);
    while (n && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ' || buf[n - 1] == '.')) buf[--n] = 0;
    char out[600];
    snprintf(out, sizeof(out), "%s (0x%08lX)", n ? buf : "error", code);
    return out;
}

std::string AccountSid(const std::string& account, std::string* error)
{
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sidLen = sizeof(sid);
    wchar_t domain[256];
    DWORD domainLen = 256;
    SID_NAME_USE use;
    if (!LookupAccountNameW(nullptr, Wide(account).c_str(), sid, &sidLen, domain, &domainLen, &use)) {
        if (error) *error = "no Windows account '" + account + "' (error " + std::to_string(GetLastError()) + ")";
        return {};
    }
    wchar_t* text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text)) {
        if (error) *error = "cannot read the SID of '" + account + "'";
        return {};
    }
    std::string s = Utf8(text);
    LocalFree(text);
    return s;
}

bool ParseIpv4(const std::string& text, uint32_t& net)
{
    in_addr a{};
    if (inet_pton(AF_INET, text.c_str(), &a) != 1) return false;
    net = a.s_addr;
    return true;
}

std::string FormatIpv4(uint32_t net)
{
    in_addr a{};
    a.s_addr = net;
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return buf;
}

uint32_t PrefixToMask(int prefixLength)
{
    if (prefixLength <= 0) return 0;
    if (prefixLength >= 32) return 0xFFFFFFFFu;
    return htonl(0xFFFFFFFFu << (32 - prefixLength));
}

std::vector<uint32_t> LocalIpv4Addresses()
{
    std::vector<uint32_t> out;
    PMIB_UNICASTIPADDRESS_TABLE table = nullptr;
    if (GetUnicastIpAddressTable(AF_INET, &table) != NO_ERROR) return out;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const uint32_t a = table->Table[i].Address.Ipv4.sin_addr.s_addr;
        if ((a & 0xFF) != 127) out.push_back(a); // loopback is handled by the driver itself
    }
    FreeMibTable(table);
    return out;
}

bool NetRedirect::StartDriver()
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) { error_ = "cannot open the service manager (error " + std::to_string(GetLastError()) + ")"; return false; }
    SC_HANDLE svc = OpenServiceW(scm, MSNET_SERVICE_NAME, SERVICE_START | SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD e = GetLastError();
        CloseServiceHandle(scm);
        error_ = e == ERROR_SERVICE_DOES_NOT_EXIST
                     ? "the network driver (MultiseatNet) is not installed: update Splitseat with setup.py"
                     : "cannot open the MultiseatNet driver service (error " + std::to_string(e) + ")";
        return false;
    }
    bool ok = true;
    SERVICE_STATUS st{};
    if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_RUNNING) {
        if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
            const DWORD e = GetLastError();
            error_ = "the network driver did not start (error " + std::to_string(e) + ")";
            if (e == ERROR_INVALID_IMAGE_HASH) error_ += ": Windows refuses its signature (test signing off?)";
            ok = false;
        } else {
            for (int i = 0; i < 50 && QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_RUNNING; ++i) Sleep(100);
        }
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok;
}

bool NetRedirect::OpenEngine()
{
    if (engine_) return true;
    FWPM_SESSION0 session{};
    session.flags = FWPM_SESSION_FLAG_DYNAMIC; // everything we add goes when this handle closes
    session.displayData.name = kName;
    session.displayData.description = kDesc;
    DWORD rc = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_DEFAULT, nullptr, &session, &engine_);
    if (rc != ERROR_SUCCESS) { engine_ = nullptr; error_ = "cannot open the Windows Filtering Platform: " + WfpError(rc); return false; }

    Transaction tx(engine_);
    if ((rc = tx.Begin()) != ERROR_SUCCESS) { error_ = "WFP transaction: " + WfpError(rc); Close(); return false; }
    FWPM_SUBLAYER0 sub{};
    sub.subLayerKey = MSNET_SUBLAYER;
    sub.displayData.name = kName;
    sub.displayData.description = kDesc;
    sub.weight = 0x8000;
    rc = FwpmSubLayerAdd0(engine_, &sub, nullptr);
    for (int i = 0; rc == ERROR_SUCCESS && i < kLayerCount; ++i) {
        FWPM_CALLOUT0 c{};
        c.calloutKey = *kLayers[i].callout;
        c.displayData.name = kLayers[i].name;
        c.displayData.description = kDesc;
        c.flags = FWPM_CALLOUT_FLAG_USES_PROVIDER_CONTEXT;
        c.applicableLayer = *kLayers[i].layer;
        rc = FwpmCalloutAdd0(engine_, &c, nullptr, nullptr);
    }
    if (rc == ERROR_SUCCESS) rc = tx.Commit();
    if (rc != ERROR_SUCCESS) { error_ = "cannot add the seat address callouts: " + WfpError(rc); Close(); return false; }
    return true;
}

void NetRedirect::Close()
{
    if (engine_) FwpmEngineClose0(engine_);
    engine_ = nullptr;
    filters_.clear();
    contexts_.clear();
    applied_.clear();
}

bool NetRedirect::Apply(const std::vector<NetSeatRule>& rules)
{
    if (engine_ && rules == applied_) return true;
    if (!engine_ && rules.empty()) return true;
    if (!OpenEngine()) return false;

    Transaction tx(engine_);
    DWORD rc = tx.Begin();
    if (rc != ERROR_SUCCESS) { error_ = "WFP transaction: " + WfpError(rc); return false; }
    for (uint64_t id : filters_) FwpmFilterDeleteById0(engine_, id);
    for (auto& key : contexts_) FwpmProviderContextDeleteByKey0(engine_, &key);

    std::vector<uint64_t> filters;
    std::vector<GUID> contexts;
    for (auto& r : rules) {
        // Who: the seat account. Windows checks each socket's process token against this
        // descriptor (FWP_ACTRL_MATCH_FILTER = CC).
        const std::wstring sddl = L"O:SYG:SYD:(A;;CC;;;" + Wide(r.sid) + L")";
        PSECURITY_DESCRIPTOR sd = nullptr;
        ULONG sdLen = 0;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, &sdLen)) {
            error_ = "bad SID " + r.sid + " for seat " + std::to_string(r.seat);
            return false;
        }
        MSNET_SEAT_CONTEXT data{};
        data.Magic = MSNET_CONTEXT_MAGIC;
        data.Seat = (ULONG)r.seat;
        data.Ipv4 = r.ipv4;
        data.Mask = r.mask;
        data.Flags = r.dualStack ? MSNET_FLAG_DUAL_STACK : 0;
        for (uint32_t a : r.local)
            if (data.LocalCount < MSNET_MAX_LOCAL) data.Local[data.LocalCount++] = a;
        FWP_BYTE_BLOB blob{ sizeof(data), (UINT8*)&data };
        FWPM_PROVIDER_CONTEXT1 ctx{};
        UuidCreate(&ctx.providerContextKey);
        ctx.displayData.name = kName;
        ctx.displayData.description = kDesc;
        ctx.type = FWPM_GENERAL_CONTEXT;
        ctx.dataBuffer = &blob;
        rc = FwpmProviderContextAdd1(engine_, &ctx, nullptr, nullptr);
        if (rc == ERROR_SUCCESS) contexts.push_back(ctx.providerContextKey);

        FWP_BYTE_BLOB sdBlob{ sdLen, (UINT8*)sd };
        FWPM_FILTER_CONDITION0 cond{};
        cond.fieldKey = FWPM_CONDITION_ALE_USER_ID;
        cond.matchType = FWP_MATCH_EQUAL;
        cond.conditionValue.type = FWP_SECURITY_DESCRIPTOR_TYPE;
        cond.conditionValue.sd = &sdBlob;
        for (int i = 0; rc == ERROR_SUCCESS && i < kLayerCount; ++i) {
            if (!r.dualStack && (i == 1 || i == 5)) continue; // IPv6 binds: only for dual-stack servers (opt-in)
            FWPM_FILTER0 f{};
            f.displayData.name = kLayers[i].name;
            f.displayData.description = kDesc;
            f.flags = FWPM_FILTER_FLAG_HAS_PROVIDER_CONTEXT;
            f.providerContextKey = ctx.providerContextKey;
            f.layerKey = *kLayers[i].layer;
            f.subLayerKey = MSNET_SUBLAYER;
            f.weight.type = FWP_EMPTY; // let WFP weigh it
            f.numFilterConditions = 1;
            f.filterCondition = &cond;
            // Inspection: the callout moves the socket and never permits or blocks it, so a
            // missing driver leaves the seat on the PC's address instead of offline.
            f.action.type = FWP_ACTION_CALLOUT_INSPECTION;
            f.action.calloutKey = *kLayers[i].callout;
            UINT64 id = 0;
            rc = FwpmFilterAdd0(engine_, &f, nullptr, &id);
            if (rc == ERROR_SUCCESS) filters.push_back(id);
        }
        LocalFree(sd);
        if (rc != ERROR_SUCCESS) { error_ = "cannot add the rules for seat " + std::to_string(r.seat) + ": " + WfpError(rc); return false; }
    }
    if ((rc = tx.Commit()) != ERROR_SUCCESS) { error_ = "cannot apply the seat address rules: " + WfpError(rc); return false; }
    filters_ = std::move(filters);
    contexts_ = std::move(contexts);
    applied_ = rules;
    error_.clear();
    return true;
}

namespace {
bool NetIoctl(DWORD code, void* out, DWORD outLen, std::string& error)
{
    HANDLE h = CreateFileW(MSNET_USER_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { error = "the network driver is not running (error " + std::to_string(GetLastError()) + ")"; return false; }
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, code, nullptr, 0, out, outLen, &got, nullptr);
    if (!ok) error = "network driver request failed (error " + std::to_string(GetLastError()) + ")";
    CloseHandle(h);
    return ok && got == outLen;
}
} // namespace

bool NetRedirect::Stats(MSNET_STATS& out)
{
    out = {};
    return NetIoctl(IOCTL_MSNET_GET_STATS, &out, sizeof(out), error_) && out.Version == MSNET_VERSION;
}

bool NetRedirect::ResetStats()
{
    return NetIoctl(IOCTL_MSNET_RESET_STATS, nullptr, 0, error_);
}

} // namespace multiseat
