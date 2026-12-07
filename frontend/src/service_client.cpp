#include "service_client.h"
#include <multiseat/protocol.h>
#include <cstdio>

ServiceClient::~ServiceClient()
{
    if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
}

void ServiceClient::Poll(double now)
{
    if (pipe_ != INVALID_HANDLE_VALUE) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) {
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
            status_ = "connection lost";
        }
        return;
    }
    if (now < nextTry_) return;
    nextTry_ = now + 2.0;

    pipe_ = CreateFileW(multiseat::kServicePipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (pipe_ != INVALID_HANDLE_VALUE) {
        DWORD mode = PIPE_READMODE_MESSAGE;
        SetNamedPipeHandleState(pipe_, &mode, nullptr, nullptr);
        status_ = "connected";
        return;
    }
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND) status_ = "service not running";
    else if (e == ERROR_PIPE_BUSY) status_ = "service busy";
    else if (e == ERROR_ACCESS_DENIED) status_ = "access denied";
    else { char b[48]; snprintf(b, sizeof(b), "error %lu", e); status_ = b; }
}
