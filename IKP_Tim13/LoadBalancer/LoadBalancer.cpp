#include "../Common/Tcp.h"
#include "../Common/FifoQueue.h"
#include "../Common/IdTable.h"

#include <condition_variable>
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
    constexpr DWORD IoTimeoutMs = 5000;

    class SocketHandle
    {
    public:
        explicit SocketHandle(SOCKET socket) noexcept : socket_(socket) {}

        SocketHandle(SocketHandle&& other) noexcept : socket_(other.socket_)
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

        SOCKET Get() const noexcept { return socket_; }

    private:
        SOCKET socket_;
    };

    struct Job
    {
        ikp::Message assignment;
        ikp::Message response;
        std::condition_variable completed;
        bool done = false;
    };

    struct ServerState
    {
        ikp::WinsockSession winsock;
        std::mutex mutex;
        ikp::IdTable<SOCKET> workers;
        ikp::IdTable<std::uint32_t> imageOwners;
        ikp::FifoQueue<std::shared_ptr<Job>> jobs;
    };

    ikp::Message MakeResponse(
        const ikp::MessageHeader& request,
        ikp::MessageType type,
        ikp::Status status)
    {
        ikp::Message response;
        response.header.type = type;
        response.header.requestId = request.requestId;
        response.header.entityId = request.entityId;
        response.header.status = status;
        return response;
    }

    void CompleteJob(Job& job, ikp::Message response)
    {
        // The caller holds the server mutex.
        job.response = std::move(response);
        job.done = true;
        job.completed.notify_one();
    }

    class WorkerRegistration
    {
    public:
        WorkerRegistration(ServerState& server, std::uint32_t id)
            : server_(server), id_(id)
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
            active_ = server_.workers.Insert(id_, socket);

            if (active_)
            {
                std::cout << "Worker " << id_ << " registered, active workers: "
                    << server_.workers.Size() << '\n';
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
            server_.workers.Erase(id_);
            active_ = false;

            std::cout << "Worker " << id_ << ' ' << reason << ", active workers: "
                << server_.workers.Size() << '\n';

            if (server_.workers.Size() == 0)
            {
                std::shared_ptr<Job> job;
                while (server_.jobs.TryPop(job))
                {
                    const auto& request = job->assignment.header;
                    server_.imageOwners.Erase(request.entityId);
                    CompleteJob(*job, MakeResponse(request,
                        ikp::MessageType::ImageResponse,
                        ikp::Status::WorkerUnavailable));
                }
            }
        }

    private:
        ServerState& server_;
        std::uint32_t id_;
        bool active_ = false;
    };

    void LogSocketError(const char* operation)
    {
        const int error = WSAGetLastError();
        std::cerr << operation << " failed. Winsock error: " << error << '\n';
    }

    bool SetTimeouts(SOCKET socket)
    {
        const auto* value = reinterpret_cast<const char*>(&IoTimeoutMs);
        const auto size = static_cast<int>(sizeof(IoTimeoutMs));

        if (setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, value, size) == SOCKET_ERROR ||
            setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, value, size) == SOCKET_ERROR)
        {
            LogSocketError("setsockopt");
            return false;
        }

        return true;
    }

    bool SendResponse(
        SOCKET socket,
        const ikp::MessageHeader& request,
        ikp::MessageType type,
        ikp::Status status)
    {
        const auto response = MakeResponse(request, type, status);
        return ikp::SendFrame(socket, response) == ikp::IoResult::Ok;
    }

    int WaitForInput(SOCKET socket, timeval* timeout)
    {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(socket, &readable);
        return select(0, &readable, nullptr, nullptr, timeout);
    }

    ikp::Status CheckLogin(const ikp::Message& request)
    {
        char username[ikp::MaxCredentialBytes + 1]{};
        char password[ikp::MaxCredentialBytes + 1]{};

        if (!ikp::ReadLogin(request, username, password))
        {
            return ikp::Status::InvalidRequest;
        }

        const bool valid = std::strcmp(username, "demo") == 0 &&
            std::strcmp(password, "demo") == 0;

        return valid ? ikp::Status::Ok : ikp::Status::InvalidCredentials;
    }

    ikp::Message QueueGeneration(ServerState& server, const ikp::MessageHeader& request)
    {
        auto job = std::make_shared<Job>();
        job->assignment.header = request;
        job->assignment.header.type = ikp::MessageType::AssignGenerate;

        std::unique_lock<std::mutex> lock(server.mutex);

        if (server.workers.Size() == 0)
        {
            return MakeResponse(request, ikp::MessageType::ImageResponse,
                ikp::Status::WorkerUnavailable);
        }

        // Worker IDs are positive. Zero reserves the image ID until completion.
        if (!server.imageOwners.Insert(request.entityId, 0))
        {
            return MakeResponse(request, ikp::MessageType::ImageResponse,
                ikp::Status::DuplicateId);
        }

        try
        {
            server.jobs.Push(job);
        }
        catch (...)
        {
            server.imageOwners.Erase(request.entityId);
            throw;
        }

        job->completed.wait(lock, [&job] { return job->done; });
        return std::move(job->response);
    }

    void HandleClient(SOCKET socket, const ikp::Message& login, ServerState& server)
    {
        const auto status = CheckLogin(login);

        if (!SendResponse(socket, login.header, ikp::MessageType::LoginResponse, status) ||
            status != ikp::Status::Ok)
        {
            return;
        }

        while (WaitForInput(socket, nullptr) > 0)
        {
            ikp::Message request;
            if (ikp::ReceiveFrame(socket, request) != ikp::IoResult::Ok)
            {
                return;
            }

            if (request.header.type != ikp::MessageType::Generate)
            {
                if (!SendResponse(socket, request.header,
                    ikp::MessageType::ImageResponse, ikp::Status::InvalidRequest))
                {
                    return;
                }

                continue;
            }

            auto response = QueueGeneration(server, request.header);
            if (ikp::SendFrame(socket, response) != ikp::IoResult::Ok)
            {
                return;
            }
        }
    }

    bool ExecuteJob(
        SOCKET socket, ServerState& server, std::uint32_t workerId, Job& job)
    {
        const auto& assignment = job.assignment.header;
        ikp::Message result;

        const bool received =
            ikp::SendFrame(socket, job.assignment) == ikp::IoResult::Ok &&
            ikp::ReceiveFrame(socket, result) == ikp::IoResult::Ok;

        const bool valid = received &&
            result.header.type == ikp::MessageType::WorkerResult &&
            result.header.requestId == assignment.requestId &&
            result.header.entityId == assignment.entityId &&
            (result.header.status != ikp::Status::Ok ||
                (result.header.width == assignment.width &&
                    result.header.height == assignment.height));

        std::lock_guard<std::mutex> lock(server.mutex);

        if (valid && result.header.status == ikp::Status::Ok)
        {
            *server.imageOwners.Find(assignment.entityId) = workerId;
        }
        else
        {
            server.imageOwners.Erase(assignment.entityId);
        }

        if (!valid)
        {
            CompleteJob(job, MakeResponse(assignment,
                ikp::MessageType::ImageResponse, ikp::Status::WorkerUnavailable));
            return false;
        }

        result.header.type = ikp::MessageType::ImageResponse;
        CompleteJob(job, std::move(result));
        return true;
    }

    void HandleWorker(SOCKET socket, const ikp::Message& first, ServerState& server)
    {
        const auto id = first.header.entityId;
        if (id == 0)
        {
            SendResponse(socket, first.header, ikp::MessageType::WorkerResponse,
                ikp::Status::InvalidRequest);
            return;
        }

        WorkerRegistration registration(server, id);
        const auto status = registration.Register(socket)
            ? ikp::Status::Ok : ikp::Status::DuplicateId;

        if (!SendResponse(socket, first.header, ikp::MessageType::WorkerResponse, status) ||
            status != ikp::Status::Ok)
        {
            return;
        }

        for (;;)
        {
            timeval timeout{};
            timeout.tv_usec = 100000;
            const int ready = WaitForInput(socket, &timeout);

            if (ready == SOCKET_ERROR)
            {
                return;
            }

            if (ready > 0)
            {
                ikp::Message message;
                if (ikp::ReceiveFrame(socket, message) != ikp::IoResult::Ok)
                {
                    return;
                }

                if (message.header.type == ikp::MessageType::UnregisterWorker &&
                    message.header.entityId == id)
                {
                    registration.Remove("unregistered");
                    SendResponse(socket, message.header,
                        ikp::MessageType::WorkerResponse, ikp::Status::Ok);
                    return;
                }

                SendResponse(socket, message.header,
                    ikp::MessageType::WorkerResponse, ikp::Status::InvalidRequest);
                continue;
            }

            std::shared_ptr<Job> job;
            {
                std::lock_guard<std::mutex> lock(server.mutex);
                server.jobs.TryPop(job);
            }

            if (job && !ExecuteJob(socket, server, id, *job))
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
            if (!SetTimeouts(socket))
            {
                return;
            }

            ikp::Message first;
            if (ikp::ReceiveFrame(socket, first) != ikp::IoResult::Ok)
            {
                return;
            }

            switch (first.header.type)
            {
            case ikp::MessageType::Login:
                HandleClient(socket, first, *server);
                break;

            case ikp::MessageType::RegisterWorker:
                HandleWorker(socket, first, *server);
                break;

            case ikp::MessageType::UnregisterWorker:
                SendResponse(socket, first.header, ikp::MessageType::WorkerResponse,
                    ikp::Status::InvalidRequest);
                break;

            default:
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
        std::cerr << "WSAStartup failed. Error: " << server->winsock.Error() << '\n';
        return 1;
    }

    const SocketHandle listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (listener.Get() == INVALID_SOCKET)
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

        if (connection.Get() == INVALID_SOCKET)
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