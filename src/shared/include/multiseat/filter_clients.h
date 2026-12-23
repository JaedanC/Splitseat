// User-mode clients for the access filter (drivers/access) and the input
// filter (drivers/input). Used by the service's policy engine.
#pragma once
#include <multiseat/access_ioctl.h>
#include <multiseat/input_ioctl.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace multiseat {

// Shared base: one control-device handle, opened on demand. The control
// devices only exist while their filter is attached to at least one device.
class FilterClient {
public:
    explicit FilterClient(const wchar_t* path) : path_(path) {}
    ~FilterClient();
    FilterClient(const FilterClient&) = delete;
    FilterClient& operator=(const FilterClient&) = delete;
    bool Open();                       // false: not installed / nothing attached / access denied
    void Close();
    bool IsOpen() const { return h_ != INVALID_HANDLE_VALUE; }
    const std::string& LastError() const { return error_; }

protected:
    bool Ioctl(DWORD code, const void* in, DWORD inLen, void* out, DWORD outLen);
    HANDLE h_ = INVALID_HANDLE_VALUE;
    const wchar_t* path_;
    std::string error_;
};

class AccessClient : public FilterClient {
public:
    AccessClient() : FilterClient(MSAC_USER_PATH) {}
    bool SetPolicy(const std::string& instanceId, unsigned long long allowedSessions);
    bool ClearPolicy(const std::string& instanceId);   // "" = all
    // Which sessions are which seat's (policies then carry seat bits, MSAC_SEAT_BIT). false = not
    // supported (an older driver still loaded: masks are session bits) or another error (LastError).
    bool SetSessionMap(const std::vector<std::pair<unsigned long, unsigned long>>& sessionSeat, bool* unsupported = nullptr);
    // DEVPKEY_Device_SessionId for the stack when it is next added (MSAC_NO_SESSION_TAG = none).
    bool SetSessionTag(const std::string& instanceId, unsigned long long session);
    // Read handle on a filtered stack, opened from kernel mode, owned by this process (nullptr on failure).
    HANDLE OpenDevice(const std::string& instanceId);
    std::unique_ptr<MSAC_STATUS> Query();
};

class InputClient : public FilterClient {
public:
    InputClient() : FilterClient(MSIN_USER_PATH) {}
    bool SetRoute(const std::string& instanceId, ULONG mode, const std::string& targetInstanceId = {});
    bool ClearRoute(const std::string& instanceId);    // the device's route ("" = every route and copy)
    // Broadcast copies (driver version 2): also deliver the device's input into 'target'.
    bool SetCopy(const std::string& instanceId, const std::string& target) { return SetRoute(instanceId, MSIN_MODE_COPY, target); }
    bool ClearCopy(const std::string& instanceId, const std::string& target);
    ULONG Version();                                   // MSIN_VERSION of the loaded driver (1: no copies; 0: not open)
    std::unique_ptr<MSIN_STATUS> Query();
    bool SetHotkey(ULONG slot, ULONG makeCode, ULONG modifiers, bool enabled);
    bool HotkeyStatus(MSIN_HOTKEY_STATUS& out);
};

} // namespace multiseat
