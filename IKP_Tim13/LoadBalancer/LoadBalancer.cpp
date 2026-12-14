#include "../Common/Tcp.h"
#include "../Common/IdTable.h"

#include <cstring>
#include <iostream>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    constexpr char DemoUsername[] = "demo";
    constexpr char DemoPassword[] = "demo";
    constexpr DWORD RequestTimeoutMs = 5000;

    enum class WorkerState
    {
        Available
    };

    using WorkerRegistry = ikp::IdTable<WorkerState>;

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

    bool SetRequestTimeouts(SOCKET socket)
    {
        const auto* timeout = reinterpret_cast<const char*>(&RequestTimeoutMs);
        const int size = static_cast<int>(sizeof(RequestTimeoutMs));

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

    ikp::Message MakeResponse(
        const ikp::Message& request, ikp::MessageType type)
    {
        ikp::Message response;
        response.header.type = type;
        response.header.requestId = request.header.requestId;
        response.header.entityId = request.header.entityId;
        response.header.status = ikp::Status::InvalidRequest;
        return response;
    }

    void HandleLogin(SOCKET socket, const ikp::Message& request)
    {
        auto response = MakeResponse(request, ikp::MessageType::LoginResponse);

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

    void HandleWorkerRequest(
        SOCKET socket, const ikp::Message& request, WorkerRegistry& workers)
    {
        auto response = MakeResponse(request, ikp::MessageType::WorkerResponse);
        const auto workerId = request.header.entityId;
        const bool registering =
            request.header.type == ikp::MessageType::RegisterWorker;

        if (registering)
        {
            response.header.status = workers.Insert(workerId, WorkerState::Available)
                ? ikp::Status::Ok
                : ikp::Status::DuplicateId;
        }
        else
        {
            response.header.status = workers.Erase(workerId)
                ? ikp::Status::Ok
                : ikp::Status::NotFound;
        }

        if (ikp::SendFrame(socket, response) != ikp::IoResult::Ok)
        {
            // A new registration should not survive a failed reply.
            if (registering && response.header.status == ikp::Status::Ok)
            {
                workers.Erase(workerId);
            }

            std::cerr << "Could not send the worker response.\n";
            return;
        }

        std::cout << (registering ? "Register" : "Unregister")
            << " worker " << workerId
            << ", status " << static_cast<unsigned>(response.header.status)
            << ", active workers: " << workers.Size() << '\n';
    }

    void HandleConnection(SOCKET socket, WorkerRegistry& workers)
    {
        ikp::Message request;
        const auto received = ikp::ReceiveFrame(socket, request);

        if (received == ikp::IoResult::Closed)
        {
            return;
        }

        if (received != ikp::IoResult::Ok)
        {
            std::cerr << "Could not receive a complete request frame.\n";
            return;
        }

        switch (request.header.type)
        {
        case ikp::MessageType::Login:
            HandleLogin(socket, request);
            break;

        case ikp::MessageType::RegisterWorker:
        case ikp::MessageType::UnregisterWorker:
            HandleWorkerRequest(socket, request, workers);
            break;

        default:
            std::cerr << "Unsupported request type: "
                << static_cast<unsigned>(request.header.type) << '\n';
            break;
        }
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

    WorkerRegistry workers;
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

        if (SetRequestTimeouts(connection.Get()))
        {
            HandleConnection(connection.Get(), workers);
        }
    }
}