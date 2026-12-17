#include "../Common/Tcp.h"
#include "../Common/IdTable.h"

#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    constexpr char DemoUsername[] = "demo";
    constexpr char DemoPassword[] = "demo";
    constexpr DWORD RequestTimeoutMs = 5000;

    class SocketHandle
    {
    public:
        explicit SocketHandle(SOCKET socket) noexcept
            : socket_(socket)
        {
        }

        SocketHandle(SocketHandle&& other) noexcept
            : socket_(other.socket_)
        {
            other.socket_ = INVALID_SOCKET;
        }

        SocketHandle(const SocketHandle&) = delete;
        SocketHandle& operator=(const SocketHandle&) = delete;

        ~SocketHandle()
        {
            if (socket_ != INVALID_SOCKET)
            {
                closesocket(socket_);
            }
        }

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

    struct ServerState
    {
        ikp::WinsockSession winsock;
        std::mutex mutex;
        ikp::IdTable<SOCKET> workers;
    };

    // Each successful registration is owned by its connection thread.
    class WorkerRegistration
    {
    public:
        WorkerRegistration(ServerState& server, std::uint32_t workerId)
            : server_(server), workerId_(workerId)
        {
        }

        WorkerRegistration(const WorkerRegistration&) = delete;
        WorkerRegistration& operator=(const WorkerRegistration&) = delete;

        ~WorkerRegistration()
        {
            Remove("disconnected");
        }

        bool Register(SOCKET socket)
        {
            std::lock_guard<std::mutex> lock(server_.mutex);
            active_ = server_.workers.Insert(workerId_, socket);

            if (active_)
            {
                std::cout << "Worker " << workerId_ << " registered"
                    << ", active workers: " << server_.workers.Size()
                    << '\n';
            }

            return active_;
        }

        void Remove(const char* reason)
        {
            if (!active_)
            {
                return;
            }

            std::lock_guard<std::mutex> lock(server_.mutex);
            server_.workers.Erase(workerId_);
            active_ = false;

            std::cout << "Worker " << workerId_ << ' ' << reason
                << ", active workers: " << server_.workers.Size() << '\n';
        }

    private:
        ServerState& server_;
        std::uint32_t workerId_;
        bool active_ = false;
    };

    void LogSocketError(const char* operation)
    {
        const int error = WSAGetLastError();
        std::cerr << operation << " failed. Winsock error: " << error << '\n';
    }

    bool SetRequestTimeouts(SOCKET socket)
    {
        const auto* timeout = reinterpret_cast<const char*>(&RequestTimeoutMs);
        const auto size = static_cast<int>(sizeof(RequestTimeoutMs));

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

    bool SendResponse(
        SOCKET socket,
        const ikp::Message& request,
        ikp::MessageType type,
        ikp::Status status)
    {
        ikp::Message response;
        response.header.type = type;
        response.header.requestId = request.header.requestId;
        response.header.entityId = request.header.entityId;
        response.header.status = status;

        if (ikp::SendFrame(socket, response) != ikp::IoResult::Ok)
        {
            std::cerr << "Could not send response for request "
                << request.header.requestId << '\n';
            return false;
        }

        return true;
    }

    void HandleLogin(SOCKET socket, const ikp::Message& request)
    {
        char username[ikp::MaxCredentialBytes + 1]{};
        char password[ikp::MaxCredentialBytes + 1]{};

        auto status = ikp::Status::InvalidRequest;

        if (ikp::ReadLogin(request, username, password))
        {
            const bool validCredentials =
                std::strcmp(username, DemoUsername) == 0 &&
                std::strcmp(password, DemoPassword) == 0;

            status = validCredentials
                ? ikp::Status::Ok
                : ikp::Status::InvalidCredentials;
        }

        if (SendResponse(socket, request, ikp::MessageType::LoginResponse, status))
        {
            std::cout << "Login request " << request.header.requestId
                << ", status " << static_cast<unsigned>(status) << '\n';
        }
    }

    bool WaitForWorkerFrame(SOCKET socket)
    {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket, &readable);

        // Idle workers may wait indefinitely. ReceiveFrame applies the
        // socket timeout once a frame starts arriving.
        if (select(0, &readable, nullptr, nullptr, nullptr) == SOCKET_ERROR)
        {
            LogSocketError("select");
            return false;
        }

        return true;
    }

    void HandleWorkerConnection(
        SOCKET socket, const ikp::Message& firstRequest, ServerState& server)
    {
        const auto workerId = firstRequest.header.entityId;
        WorkerRegistration registration(server, workerId);

        const auto status = registration.Register(socket)
            ? ikp::Status::Ok
            : ikp::Status::DuplicateId;

        if (!SendResponse(socket, firstRequest, ikp::MessageType::WorkerResponse, status) ||
            status != ikp::Status::Ok)
        {
            return;
        }

        while (WaitForWorkerFrame(socket))
        {
            ikp::Message request;
            const auto received = ikp::ReceiveFrame(socket, request);

            if (received == ikp::IoResult::Closed)
            {
                return;
            }

            if (received != ikp::IoResult::Ok)
            {
                std::cerr << "Could not receive a complete worker frame.\n";
                return;
            }

            if (request.header.type == ikp::MessageType::UnregisterWorker &&
                request.header.entityId == workerId)
            {
                registration.Remove("unregistered");
                SendResponse(socket, request, ikp::MessageType::WorkerResponse,
                    ikp::Status::Ok);
                return;
            }

            if (!SendResponse(socket, request, ikp::MessageType::WorkerResponse,
                ikp::Status::InvalidRequest))
            {
                return;
            }
        }
    }

    void HandleConnection(SocketHandle connection, std::shared_ptr<ServerState> server)
    {
        try
        {
            const auto socket = connection.Get();
            if (!SetRequestTimeouts(socket))
            {
                return;
            }

            ikp::Message request;
            const auto received = ikp::ReceiveFrame(socket, request);

            if (received == ikp::IoResult::Closed)
            {
                return;
            }

            if (received != ikp::IoResult::Ok)
            {
                std::cerr << "Could not receive the first request frame.\n";
                return;
            }

            switch (request.header.type)
            {
            case ikp::MessageType::Login:
                HandleLogin(socket, request);
                break;

            case ikp::MessageType::RegisterWorker:
                HandleWorkerConnection(socket, request, *server);
                break;

            case ikp::MessageType::UnregisterWorker:
                SendResponse(socket, request, ikp::MessageType::WorkerResponse,
                    ikp::Status::InvalidRequest);
                break;

            default:
                std::cerr << "Unsupported first message type.\n";
                break;
            }
        }
        catch (const std::exception& error)
        {
            std::cerr << "Connection handler failed: " << error.what() << '\n';
        }
    }
}

int main()
{
    const auto server = std::make_shared<ServerState>();

    if (server->winsock.Error() != 0)
    {
        std::cerr << "WSAStartup failed. Winsock error: "
            << server->winsock.Error() << '\n';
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
        SocketHandle connection(accept(listener.Get(), nullptr, nullptr));

        if (!connection.IsValid())
        {
            LogSocketError("accept");
            return 1;
        }

        try
        {
            std::thread handler(HandleConnection, std::move(connection), server);
            handler.detach();
        }
        catch (const std::exception& error)
        {
            std::cerr << "Could not start connection handler: "
                << error.what() << '\n';
        }
    }
}