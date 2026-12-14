#pragma once

#include <winsock2.h>

#include "Protocol.h"

namespace ikp
{
    class WinsockSession
    {
    public:
        WinsockSession() noexcept;
        ~WinsockSession();

        WinsockSession(const WinsockSession&) = delete;
        WinsockSession& operator=(const WinsockSession&) = delete;

        int Error() const noexcept
        {
            return error_;
        }

    private:
        int error_;
    };

    enum class IoResult
    {
        Ok,
        Closed,
        Truncated,
        SocketError,
        InvalidMessage,
        OutOfMemory
    };

    // Callers serialize concurrent writes to the same socket.
    IoResult SendFrame(SOCKET socket, const Message& message) noexcept;
    IoResult ReceiveFrame(SOCKET socket, Message& message) noexcept;
}