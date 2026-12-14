#include "../Common/Tcp.h"

#include <cstring>
#include <iostream>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    constexpr char DemoUsername[] = "demo";
    constexpr char DemoPassword[] = "demo";
    constexpr DWORD LoginTimeoutMs = 5000;

    class SocketHandle
    {
    public:
        explicit SocketHandle(SOCKET socket) noexcept
            : socket_(socket)
        {
        }

        ~SocketHandle()
        {
            if (socket_ != INVALID_SOCKET)
            {
                closesocket(socket_);
            }
        }

        SocketHandle(const SocketHandle&) = delete;
        SocketHandle& operator=(const SocketHandle&) = delete;

        SOCKET Get() const noexcept
        {
            return socket_;
        }

        bool IsValid() const noexcept
        {
            return socket_ != INVALID_SOCKET;
        }

    private:
        SOCKET socket_;
    };

    void LogSocketError(const char* operation)
    {
        const int error = WSAGetLastError();
        std::cerr << operation << " failed. Winsock error: " << error << '\n';
    }

    bool SetLoginTimeouts(SOCKET socket)
    {
        const auto* timeout = reinterpret_cast<const char*>(&LoginTimeoutMs);
        const int size = static_cast<int>(sizeof(LoginTimeoutMs));

        if (setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, timeout, size) == SOCKET_ERROR)
        {
            LogSocketError("setsockopt(SO_RCVTIMEO)");
            return false;
        }

        if (setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, timeout, size) == SOCKET_ERROR)
        {
            LogSocketError("setsockopt(SO_SNDTIMEO)");
            return false;
        }

        return true;
    }

    void HandleLogin(SOCKET socket)
    {
        ikp::Message request;
        const auto received = ikp::ReceiveFrame(socket, request);

        if (received == ikp::IoResult::Closed)
        {
            return;
        }

        if (received != ikp::IoResult::Ok)
        {
            std::cerr << "Could not receive a complete login frame.\n";
            return;
        }

        ikp::Message response;
        response.header.type = ikp::MessageType::LoginResponse;
        response.header.requestId = request.header.requestId;
        response.header.status = ikp::Status::InvalidRequest;

        char username[ikp::MaxCredentialBytes + 1]{};
        char password[ikp::MaxCredentialBytes + 1]{};

        if (ikp::ReadLogin(request, username, password))
        {
            const bool validCredentials =
                std::strcmp(username, DemoUsername) == 0 &&
                std::strcmp(password, DemoPassword) == 0;

            response.header.status = validCredentials
                ? ikp::Status::Ok
                : ikp::Status::InvalidCredentials;
        }

        if (ikp::SendFrame(socket, response) != ikp::IoResult::Ok)
        {
            std::cerr << "Could not send the login response.\n";
            return;
        }

        std::cout << "Login request " << response.header.requestId
            << ", status "
            << static_cast<unsigned>(response.header.status) << '\n';
    }
}

int main()
{
    ikp::WinsockSession winsock;
    if (winsock.Error() != 0)
    {
        std::cerr << "WSAStartup failed. Winsock error: "
            << winsock.Error() << '\n';
        return 1;
    }

    const SocketHandle listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (!listener.IsValid())
    {
        LogSocketError("socket");
        return 1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(ikp::LoadBalancerPort);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listener.Get(), reinterpret_cast<const sockaddr*>(&address),
        static_cast<int>(sizeof(address))) == SOCKET_ERROR)
    {
        LogSocketError("bind");
        return 1;
    }

    if (listen(listener.Get(), SOMAXCONN) == SOCKET_ERROR)
    {
        LogSocketError("listen");
        return 1;
    }

    std::cout << "LoadBalancer listening on 127.0.0.1:"
        << ikp::LoadBalancerPort << '\n';

    for (;;)
    {
        const SocketHandle connection(accept(listener.Get(), nullptr, nullptr));
        if (!connection.IsValid())
        {
            LogSocketError("accept");
            return 1;
        }

        if (SetLoginTimeouts(connection.Get()))
        {
            HandleLogin(connection.Get());
        }
    }
}