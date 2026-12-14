// User-mode side of the per-seat network addresses (drivers/net, multiseat/net_ioctl.h): starts
// the MultiseatNet driver and keeps one set of WFP rules in a dynamic WFP session, so every rule
// disappears when the session is closed or this process ends (a crash included).
// Needs administrator rights (the service runs it as SYSTEM).
#pragma once
#include <multiseat/net_ioctl.h>

#include <cstdint>
#include <string>
#include <vector>

namespace multiseat {

struct NetSeatRule {
    int seat = 0;            // 0-based, for the driver's counters
    std::string sid;         // the seat account's SID, "S-1-5-21-..."
    uint32_t ipv4 = 0;       // the seat's address, network byte order
    uint32_t mask = 0;       // its subnet mask, network byte order
    bool dualStack = false;  // MSNET_FLAG_DUAL_STACK: also move [::] binds (breaks IPv6-only sockets)
    std::vector<uint32_t> local; // the PC's own IPv4 addresses, network order (MSNET_MAX_LOCAL used)
    bool operator==(const NetSeatRule& o) const
    {
        return seat == o.seat && sid == o.sid && ipv4 == o.ipv4 && mask == o.mask && dualStack == o.dualStack && local == o.local;
    }
};

class NetRedirect {
public:
    NetRedirect() = default;
    ~NetRedirect() { Close(); }
    NetRedirect(const NetRedirect&) = delete;
    NetRedirect& operator=(const NetRedirect&) = delete;

    // Starts the driver (demand-start kernel service) if it is not running.
    bool StartDriver();
    // Replaces every rule with these (nothing is changed if they equal the current ones).
    // An empty list removes them all.
    bool Apply(const std::vector<NetSeatRule>& rules);
    const std::vector<NetSeatRule>& Applied() const { return applied_; }
    // Closes the WFP session: every rule is gone.
    void Close();
    bool Stats(MSNET_STATS& out);
    bool ResetStats();
    const std::string& LastError() const { return error_; }

private:
    bool OpenEngine();
    HANDLE engine_ = nullptr;
    std::vector<uint64_t> filters_;
    std::vector<GUID> contexts_;
    std::vector<NetSeatRule> applied_;
    std::string error_;
};

// Helpers shared by the service, the frontend and MultiseatNetCtl.
std::string AccountSid(const std::string& account, std::string* error = nullptr); // "" if unknown
bool ParseIpv4(const std::string& text, uint32_t& net);                          // "a.b.c.d" -> network order
std::string FormatIpv4(uint32_t net);
uint32_t PrefixToMask(int prefixLength);                                          // network order
std::string WfpError(unsigned long code);
std::vector<uint32_t> LocalIpv4Addresses(); // every IPv4 address on this PC, network order

} // namespace multiseat
