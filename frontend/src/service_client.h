// Client side of the frontend <-> session-0 service named pipe.
// First pass: only probes whether the service pipe exists; the protocol
// (device database, routing table, policy pushes) lands with milestone 5.
#pragma once
#include <windows.h>
#include <string>

class ServiceClient {
public:
    ~ServiceClient();
    void Poll(double now);        // retries the connection every couple of seconds
    bool Connected() const { return pipe_ != INVALID_HANDLE_VALUE; }
    const std::string& Status() const { return status_; }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    double nextTry_ = 0;
    std::string status_ = "not connected";
};
