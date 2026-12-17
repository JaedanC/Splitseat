// Own network (NetMode::Own) support check: does this PC have what per-seat network compartments
// need? Learned on branch compartment-test (MultiseatCompartmentCtl):
//   - HCN (computenetwork.dll) creates the namespace = compartment, network and endpoint;
//   - the HNS v1 call (vmcompute.dll HNSCall) "host attach" puts the endpoint's adapter into the
//     compartment;
//   - both need the Host Network Service, which the Windows feature "Containers" installs.
// Windows 10 is treated the same way: if something is missing there, the mode is simply not
// offered.
#include <multiseat/config.h>

#include <windows.h>

namespace multiseat {

namespace {

bool ServiceExists(const wchar_t* name)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE s = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(scm);
    return s != nullptr;
}

bool HasExports(const wchar_t* dll, std::initializer_list<const char*> names)
{
    // LOAD_LIBRARY_AS_IMAGE_RESOURCE would not resolve exports; a plain load from System32 is fine
    // (both are inbox DLLs with no side effects on load).
    HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    bool all = true;
    for (const char* n : names) all = all && GetProcAddress(m, n) != nullptr;
    FreeLibrary(m);
    return all;
}

} // namespace

OwnNetworkSupport CheckOwnNetworkSupport()
{
    OwnNetworkSupport r;
    if (!ServiceExists(L"hns")) {
        r.reason = "Needs the Windows feature \"Containers\" (Host Network Service), then a restart.";
        return r;
    }
    if (!HasExports(L"computenetwork.dll", { "HcnCreateNamespace", "HcnCreateNetwork", "HcnCreateEndpoint", "HcnModifyNamespace" })) {
        r.reason = "This version of Windows lacks the network calls Splitseat needs (computenetwork.dll).";
        return r;
    }
    if (!HasExports(L"vmcompute.dll", { "HNSCall" })) {
        r.reason = "This version of Windows lacks the network calls Splitseat needs (vmcompute.dll).";
        return r;
    }
    r.available = true;
    return r;
}

} // namespace multiseat
