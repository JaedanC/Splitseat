#include <multiseat/pipe.h>
#include <multiseat/protocol.h>

#include <sddl.h>

namespace multiseat {

PipeChannel::PipeChannel(HANDLE pipe)
    : pipe_(pipe),
      readEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      writeEvent_(CreateEventW(nullptr, TRUE, FALSE, nullptr))
{
}

PipeChannel::~PipeChannel()
{
    Close();
    CloseHandle(readEvent_);
    CloseHandle(writeEvent_);
}

void PipeChannel::Close()
{
    HANDLE h = pipe_;
    pipe_ = INVALID_HANDLE_VALUE;
    if (h != INVALID_HANDLE_VALUE) {
        CancelIoEx(h, nullptr);
        CloseHandle(h);
    }
}

std::unique_ptr<PipeChannel> PipeChannel::Connect(const wchar_t* name, DWORD* err)
{
    HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = GetLastError();
        return nullptr;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
    if (err) *err = 0;
    return std::make_unique<PipeChannel>(h);
}

HANDLE PipeChannel::CreateServerInstance(const wchar_t* name, bool first, DWORD* err)
{
    // SYSTEM, administrators and the creating user get full access; interactive
    // users (every seat) and NETWORK SERVICE (termsrv, where the Multiseat protocol
    // provider runs) may connect and read/write. Remote clients are refused.
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, FALSE };
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;OW)(A;;GRGW;;;IU)(A;;GRGW;;;NS)",
                                                              SDDL_REVISION_1, &sd, nullptr))
        sa.lpSecurityDescriptor = sd;
    const DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    HANDLE h = CreateNamedPipeW(name, openMode, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, &sa);
    if (err) *err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (sd) LocalFree(sd);
    return h;
}

bool PipeChannel::WaitForClient(HANDLE pipe, HANDLE cancel)
{
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool connected = false;
    if (ConnectNamedPipe(pipe, &ov)) {
        connected = true;
    } else {
        const DWORD e = GetLastError();
        if (e == ERROR_PIPE_CONNECTED) {
            connected = true; // client arrived between create and connect
        } else if (e == ERROR_IO_PENDING) {
            HANDLE waits[2] = { ov.hEvent, cancel };
            const DWORD r = WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, INFINITE);
            DWORD dummy = 0;
            if (r == WAIT_OBJECT_0) {
                connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
            } else {
                CancelIoEx(pipe, &ov);
                GetOverlappedResult(pipe, &ov, &dummy, TRUE);
            }
        }
    }
    CloseHandle(ov.hEvent);
    return connected;
}

bool PipeChannel::Read(std::string& msg, HANDLE cancel, DWORD timeoutMs)
{
    msg.clear();
    char buf[64 * 1024];
    for (;;) {
        if (pipe_ == INVALID_HANDLE_VALUE) return false;
        OVERLAPPED ov{};
        ov.hEvent = readEvent_;
        ResetEvent(readEvent_);
        if (!ReadFile(pipe_, buf, sizeof(buf), nullptr, &ov)) {
            const DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) {
                HANDLE waits[2] = { readEvent_, cancel };
                const DWORD r = WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, timeoutMs);
                if (r != WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    CancelIoEx(pipe_, &ov);
                    GetOverlappedResult(pipe_, &ov, &dummy, TRUE);
                    return false;
                }
            } else if (e != ERROR_MORE_DATA) {
                return false;
            }
        }
        DWORD got = 0;
        const BOOL ok = GetOverlappedResult(pipe_, &ov, &got, FALSE);
        const DWORD e = ok ? 0 : GetLastError();
        if (!ok && e != ERROR_MORE_DATA) return false;
        msg.append(buf, got);
        if (msg.size() > kMaxMessageBytes) return false;
        if (ok) return true; // message complete; otherwise keep reading the rest
    }
}

bool PipeChannel::Write(const std::string& msg, DWORD timeoutMs)
{
    std::lock_guard<std::mutex> lock(writeMutex_);
    if (pipe_ == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED ov{};
    ov.hEvent = writeEvent_;
    ResetEvent(writeEvent_);
    if (!WriteFile(pipe_, msg.data(), (DWORD)msg.size(), nullptr, &ov)) {
        if (GetLastError() != ERROR_IO_PENDING) return false;
        if (WaitForSingleObject(writeEvent_, timeoutMs) != WAIT_OBJECT_0) {
            DWORD dummy = 0;
            CancelIoEx(pipe_, &ov);
            GetOverlappedResult(pipe_, &ov, &dummy, TRUE);
            return false;
        }
    }
    DWORD written = 0;
    return GetOverlappedResult(pipe_, &ov, &written, FALSE) && written == msg.size();
}

} // namespace multiseat
