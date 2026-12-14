#include "pch.h"
#include "Tcp.h"

#include <new>
#include <utility>

#pragma comment(lib, "Ws2_32.lib")

namespace ikp
{
    namespace
    {
        IoResult SendAll(
            SOCKET socket, const std::uint8_t* bytes, int size) noexcept
        {
            while (size > 0)
            {
                const int count = send(
                    socket, reinterpret_cast<const char*>(bytes), size, 0);

                if (count == SOCKET_ERROR)
                {
                    return IoResult::SocketError;
                }

                if (count == 0)
                {
                    return IoResult::Closed;
                }

                bytes += count;
                size -= count;
            }

            return IoResult::Ok;
        }

        IoResult ReceiveAll(
            SOCKET socket, std::uint8_t* bytes, int size) noexcept
        {
            int received = 0;

            while (received < size)
            {
                const int count = recv(
                    socket,
                    reinterpret_cast<char*>(bytes + received),
                    size - received,
                    0);

                if (count == SOCKET_ERROR)
                {
                    return IoResult::SocketError;
                }

                if (count == 0)
                {
                    return received == 0 ? IoResult::Closed : IoResult::Truncated;
                }

                received += count;
            }

            return IoResult::Ok;
        }
    }

    WinsockSession::WinsockSession() noexcept
    {
        WSADATA data{};
        error_ = WSAStartup(MAKEWORD(2, 2), &data);
    }

    WinsockSession::~WinsockSession()
    {
        if (error_ == 0)
        {
            WSACleanup();
        }
    }

    IoResult SendFrame(SOCKET socket, const Message& message) noexcept
    {
        std::uint8_t bytes[HeaderSize];

        if (!EncodeHeader(message.header, bytes) ||
            (message.header.payloadSize > 0 && !message.payload))
        {
            return IoResult::InvalidMessage;
        }

        const auto result = SendAll(socket, bytes, static_cast<int>(HeaderSize));

        if (result != IoResult::Ok)
        {
            return result;
        }

        return SendAll(
            socket,
            message.payload.get(),
            static_cast<int>(message.header.payloadSize));
    }

    IoResult ReceiveFrame(SOCKET socket, Message& message) noexcept
    {
        std::uint8_t bytes[HeaderSize];
        const auto result = ReceiveAll(socket, bytes, static_cast<int>(HeaderSize));

        if (result != IoResult::Ok)
        {
            return result;
        }

        Message received;

        if (!DecodeHeader(bytes, received.header))
        {
            return IoResult::InvalidMessage;
        }

        const auto size = received.header.payloadSize;

        if (size > 0)
        {
            received.payload.reset(new (std::nothrow) std::uint8_t[size]);

            if (!received.payload)
            {
                return IoResult::OutOfMemory;
            }

            const auto payloadResult = ReceiveAll(
                socket, received.payload.get(), static_cast<int>(size));

            if (payloadResult != IoResult::Ok)
            {
                return payloadResult == IoResult::Closed
                    ? IoResult::Truncated
                    : payloadResult;
            }
        }

        message = std::move(received);
        return IoResult::Ok;
    }
}