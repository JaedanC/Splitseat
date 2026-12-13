// Message-mode named pipe channel with overlapped I/O, so one thread can block
// in Read() while another calls Write() on the same pipe. Used by the service
// (server side) and by agents/frontend (client side).
#pragma once
#include <windows.h>

#include <memory>
#include <mutex>
#include <string>

namespace multiseat {

class PipeChannel {
public:
    explicit PipeChannel(HANDLE pipe);
    ~PipeChannel();
    PipeChannel(const PipeChannel&) = delete;
    PipeChannel& operator=(const PipeChannel&) = delete;

    // Client: connect to an existing server. Returns null and sets *err on failure
    // (ERROR_FILE_NOT_FOUND = no server, ERROR_PIPE_BUSY = all instances busy).
    static std::unique_ptr<PipeChannel> Connect(const wchar_t* name, DWORD* err);

    // Server: create one listening instance (first = refuse if another server
    // already owns the name) and wait for a client, or for 'cancel' to be set.
    static HANDLE CreateServerInstance(const wchar_t* name, bool first, DWORD* err);
    static bool WaitForClient(HANDLE pipe, HANDLE cancel);

    // Blocks until one whole message arrives. Returns false on disconnect,
    // error, timeout, or when 'cancel' (optional) is signalled.
    bool Read(std::string& msg, HANDLE cancel = nullptr, DWORD timeoutMs = INFINITE);
    // Thread-safe. Fails (and the caller should drop the client) if the peer
    // has not drained its buffer within the timeout.
    bool Write(const std::string& msg, DWORD timeoutMs = 5000);
    void Close();
    HANDLE handle() const { return pipe_; }

private:
    HANDLE pipe_;
    HANDLE readEvent_;
    HANDLE writeEvent_;
    std::mutex writeMutex_;
};

} // namespace multiseat
