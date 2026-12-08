// Turns the active config into driver state:
//  - each enabled seat gets its own virtual keyboard and mouse (vinput, index 91 + seat)
//  - each assigned device's keyboard/mouse collections are routed (input filter)
//    into its seat's virtual keyboard/mouse
//  - assigned devices and seat virtual devices may only be opened from their
//    seat's session, plus session 0 where Windows services run (access filter);
//    a seat nobody is signed in to: no user session at all
// Re-applied on config changes and every few seconds (hot-plug, logons), pushing
// only differences. Stop() returns the drivers to pass-through.
#pragma once
#include <multiseat/config.h>
#include <multiseat/driver_report.h>
#include <multiseat/filter_clients.h>
#include <multiseat/vinput_client.h>

#include <functional>
#include <mutex>
#include <string>
#include <thread>

class PolicyEngine {
public:
    using ReportCallback = std::function<void(const multiseat::DriverReport&)>;
    explicit PolicyEngine(ReportCallback onReportChanged);
    ~PolicyEngine();

    void Start(const multiseat::Config& config, uint64_t revision);
    void SetConfig(const multiseat::Config& config, uint64_t revision);
    void Stop();                                   // clears routes/policies, removes seat virtual devices
    multiseat::DriverReport Report() const;

    static constexpr ULONG kSeatDeviceIndexBase = 91; // seat 1 -> KBD91 / MOU91

private:
    void Run();
    void ApplyOnce();
    void ResetDrivers();

    ReportCallback onReportChanged_;
    mutable std::mutex mu_;
    multiseat::Config config_;
    uint64_t revision_ = 0;
    multiseat::DriverReport report_;
    std::string reportFingerprint_;
    HANDLE wake_ = nullptr, stop_ = nullptr;
    std::thread thread_;
    // Driver handles: only used on the engine thread (and in Stop after it ends).
    multiseat::VInputClient vinput_;
    multiseat::AccessClient access_;
    multiseat::InputClient input_;
};
