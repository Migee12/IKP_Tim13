#include "../Common/Tcp.h"
#include "../Common/FifoQueue.h"
#include "../Common/IdTable.h"
#include "TaskPool.h"
#include "ServerShutdown.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    constexpr DWORD IoTimeoutMs = 5000;
    constexpr std::size_t ResultThreadCount = 4;

    class SocketHandle
    {
    public:
        explicit SocketHandle(SOCKET socket) noexcept : socket_(socket)
        {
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

    private:
        SOCKET socket_;
    };

    struct Job
    {
        SOCKET client = INVALID_SOCKET;
        ikp::Message assignment;
        std::promise<bool> completed;
    };

    struct WorkerState
    {
        std::uint32_t id = 0;
        bool connected = true;
        bool ready = false;
        bool busy = false;

        WorkerState* next = nullptr;
        std::shared_ptr<Job> assigned;
        ikp::FifoQueue<std::shared_ptr<Job>> retrievals;
    };

    struct ImageOwner
    {
        bool pending = true;
        std::weak_ptr<WorkerState> worker;
    };

    struct ServerState
    {
        ikp::WinsockSession winsock;

        // Protects the registry, request queues and Worker state.
        std::mutex mutex;
        ikp::IdTable<std::shared_ptr<WorkerState>> workers;
        ikp::IdTable<ImageOwner> imageOwners;
        ikp::FifoQueue<std::shared_ptr<Job>> generations;
        WorkerState* firstWorker = nullptr;

        ikp::TaskPool<1> responseSender;
        ikp::TaskPool<ResultThreadCount> resultReceivers;

        std::condition_variable schedulerWake;
        bool schedulingRequested = false;
        bool stoppingScheduler = false;
        std::thread scheduler;

        ~ServerState()
        {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stoppingScheduler = true;
            }

            schedulerWake.notify_one();

            if (scheduler.joinable())
            {
                scheduler.join();
            }
        }
    };

    // The caller holds server.mutex.
    void RequestScheduling(ServerState& server)
    {
        server.schedulingRequested = true;
        server.schedulerWake.notify_one();
    }

    void RunScheduler(ServerState& server)
    {
        for (;;)
        {
            std::unique_lock<std::mutex> lock(server.mutex);

            server.schedulerWake.wait(lock, [&server]
                {
                    return server.stoppingScheduler || server.schedulingRequested;
                });

            if (server.stoppingScheduler)
            {
                return;
            }

            server.schedulingRequested = false;

            if (ikp::ConsoleStop::Requested())
            {
                continue;
            }

            for (auto* worker = server.firstWorker; worker != nullptr;
                worker = worker->next)
            {
                if (!worker->ready || worker->busy)
                {
                    continue;
                }

                std::shared_ptr<Job> job;
                if (!worker->retrievals.TryPop(job) &&
                    !server.generations.TryPop(job))
                {
                    continue;
                }

                worker->busy = true;
                worker->assigned = std::move(job);

                const auto& request = worker->assigned->assignment.header;
                std::cout << "TS assigned "
                    << (request.type == ikp::MessageType::AssignGenerate
                        ? "generation" : "retrieval")
                    << " of image " << request.entityId
                    << " to Worker " << worker->id << '\n';
            }
        }
    }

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

    void QueueJobResponse(
        ServerState& server,
        const std::shared_ptr<Job>& job,
        ikp::Message response)
    {
        try
        {
            server.responseSender.Submit(
                [job, response = std::move(response)]()
                {
                    const bool sent =
                        ikp::SendFrame(job->client, response) == ikp::IoResult::Ok;

                    job->completed.set_value(sent);
                });
        }
        catch (...)
        {
            job->completed.set_exception(std::current_exception());
        }
    }

    void FailJob(ServerState& server, const std::shared_ptr<Job>& job)
    {
        QueueJobResponse(server, job, MakeResponse(
            job->assignment.header,
            ikp::MessageType::ImageResponse,
            ikp::Status::WorkerUnavailable));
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

        bool Register()
        {
            auto worker = std::make_shared<WorkerState>();
            worker->id = id_;

            std::lock_guard<std::mutex> lock(server_.mutex);

            if (!server_.workers.Insert(id_, worker))
            {
                return false;
            }

            worker->next = server_.firstWorker;
            server_.firstWorker = worker.get();
            worker_ = std::move(worker);

            std::cout << "Worker " << id_ << " registered, active workers: "
                << server_.workers.Size() << '\n';
            return true;
        }

        const std::shared_ptr<WorkerState>& State() const noexcept
        {
            return worker_;
        }

        void MarkReady()
        {
            std::lock_guard<std::mutex> lock(server_.mutex);
            worker_->ready = true;
            RequestScheduling(server_);
        }

        void Remove(const char* reason)
        {
            if (!worker_)
            {
                return;
            }

            std::lock_guard<std::mutex> lock(server_.mutex);
            worker_->connected = false;

            auto link = &server_.firstWorker;
            while (*link != nullptr && *link != worker_.get())
            {
                link = &(*link)->next;
            }

            if (*link != nullptr)
            {
                *link = worker_->next;
            }

            server_.workers.Erase(id_);

            if (worker_->assigned)
            {
                auto job = std::move(worker_->assigned);

                if (job->assignment.header.type == ikp::MessageType::AssignGenerate)
                {
                    server_.imageOwners.Erase(job->assignment.header.entityId);
                }

                FailJob(server_, job);
            }

            std::shared_ptr<Job> job;
            while (worker_->retrievals.TryPop(job))
            {
                FailJob(server_, job);
            }

            if (server_.workers.Size() == 0)
            {
                while (server_.generations.TryPop(job))
                {
                    server_.imageOwners.Erase(job->assignment.header.entityId);
                    FailJob(server_, job);
                }
            }

            worker_.reset();
            RequestScheduling(server_);

            std::cout << "Worker " << id_ << ' ' << reason
                << ", active workers: " << server_.workers.Size() << '\n';
        }

    private:
        ServerState& server_;
        std::uint32_t id_;
        std::shared_ptr<WorkerState> worker_;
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
        while (!ikp::ConsoleStop::Requested())
        {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(socket, &readable);

            timeval idlePoll{};
            idlePoll.tv_usec = 200000;

            const int ready = select(
                0, &readable, nullptr, nullptr, timeout ? timeout : &idlePoll);

            if (ready != 0 || timeout != nullptr)
            {
                return ready;
            }
        }

        return 0;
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

    ikp::Status QueueGeneration(ServerState& server, const std::shared_ptr<Job>& job)
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        const auto imageId = job->assignment.header.entityId;

        if (ikp::ConsoleStop::Requested() || server.workers.Size() == 0)
        {
            return ikp::Status::WorkerUnavailable;
        }

        const auto* existing = server.imageOwners.Find(imageId);
        if (existing != nullptr)
        {
            const auto worker = existing->worker.lock();

            if (existing->pending || (worker && worker->connected))
            {
                return ikp::Status::DuplicateId;
            }

            server.imageOwners.Erase(imageId);
        }

        server.imageOwners.Insert(imageId, ImageOwner{});

        try
        {
            server.generations.Push(job);
        }
        catch (...)
        {
            server.imageOwners.Erase(imageId);
            throw;
        }

        RequestScheduling(server);
        return ikp::Status::Ok;
    }

    ikp::Status QueueRetrieval(ServerState& server, const std::shared_ptr<Job>& job)
    {
        std::lock_guard<std::mutex> lock(server.mutex);

        if (ikp::ConsoleStop::Requested())
        {
            return ikp::Status::WorkerUnavailable;
        }

        const auto imageId = job->assignment.header.entityId;
        const auto* owner = server.imageOwners.Find(imageId);

        if (owner == nullptr)
        {
            return ikp::Status::NotFound;
        }

        if (owner->pending)
        {
            return ikp::Status::WorkerUnavailable;
        }

        const auto worker = owner->worker.lock();
        if (!worker || !worker->connected)
        {
            server.imageOwners.Erase(imageId);
            return ikp::Status::NotFound;
        }

        worker->retrievals.Push(job);
        RequestScheduling(server);
        return ikp::Status::Ok;
    }

    void HandleClient(
        SOCKET socket,
        const ikp::Message& login,
        ServerState& server)
    {
        const auto loginStatus = CheckLogin(login);
        if (!SendResponse(socket, login.header,
            ikp::MessageType::LoginResponse, loginStatus) ||
            loginStatus != ikp::Status::Ok)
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

            auto job = std::make_shared<Job>();
            job->client = socket;
            job->assignment.header = request.header;
            auto sent = job->completed.get_future();

            auto status = ikp::Status::InvalidRequest;

            switch (request.header.type)
            {
            case ikp::MessageType::Generate:
                job->assignment.header.type = ikp::MessageType::AssignGenerate;
                status = QueueGeneration(server, job);
                break;

            case ikp::MessageType::Retrieve:
                job->assignment.header.type = ikp::MessageType::AssignRetrieve;
                status = QueueRetrieval(server, job);
                break;

            default:
                break;
            }

            if (status != ikp::Status::Ok)
            {
                QueueJobResponse(server, job, MakeResponse(
                    request.header, ikp::MessageType::ImageResponse, status));
            }

            // Keep the client socket alive until TSP finishes sending.
            if (!sent.get())
            {
                return;
            }
        }
    }

    void HandleFailedAssignment(ServerState& server, const std::shared_ptr<Job>& job)
    {
        if (job->assignment.header.type == ikp::MessageType::AssignGenerate)
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            server.imageOwners.Erase(job->assignment.header.entityId);
        }

        FailJob(server, job);
    }

    bool ReceiveWorkerResult(
        SOCKET socket,
        ServerState& server,
        std::uint32_t workerId,
        WorkerRegistration& registration,
        const std::shared_ptr<Job>& job)
    {
        const auto& assignment = job->assignment.header;
        const bool generating = assignment.type == ikp::MessageType::AssignGenerate;

        ikp::Message result;
        if (ikp::ReceiveFrame(socket, result) != ikp::IoResult::Ok)
        {
            HandleFailedAssignment(server, job);
            return false;
        }

        if (result.header.type == ikp::MessageType::UnregisterWorker &&
            result.header.entityId == workerId)
        {
            registration.Remove("unregistered");
            SendResponse(socket, result.header,
                ikp::MessageType::WorkerResponse, ikp::Status::Ok);
            HandleFailedAssignment(server, job);
            return false;
        }

        const bool valid =
            result.header.type == ikp::MessageType::WorkerResult &&
            result.header.requestId == assignment.requestId &&
            result.header.entityId == assignment.entityId &&
            (!generating || result.header.status != ikp::Status::Ok ||
                (result.header.width == assignment.width &&
                    result.header.height == assignment.height));

        if (!valid)
        {
            HandleFailedAssignment(server, job);
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(server.mutex);

            if (generating && result.header.status == ikp::Status::Ok)
            {
                auto* owner = server.imageOwners.Find(assignment.entityId);
                owner->worker = registration.State();
                owner->pending = false;
            }
            else if (generating || result.header.status == ikp::Status::NotFound)
            {
                server.imageOwners.Erase(assignment.entityId);
            }
        }

        result.header.type = ikp::MessageType::ImageResponse;
        QueueJobResponse(server, job, std::move(result));
        return true;
    }

    bool ExecuteJob(
        SOCKET socket,
        ServerState& server,
        std::uint32_t workerId,
        WorkerRegistration& registration,
        const std::shared_ptr<Job>& job)
    {
        if (ikp::ConsoleStop::Requested() ||
            ikp::SendFrame(socket, job->assignment) != ikp::IoResult::Ok)
        {
            HandleFailedAssignment(server, job);
            return false;
        }

        try
        {
            auto resultRead = server.resultReceivers.Submit(
                [socket, &server, workerId, &registration, job]()
                {
                    return ReceiveWorkerResult(
                        socket, server, workerId, registration, job);
                });

            return resultRead.get();
        }
        catch (const std::exception& error)
        {
            std::cerr << "Result processing failed: " << error.what() << '\n';
            HandleFailedAssignment(server, job);
            return false;
        }
    }

    void HandleWorker(
        SOCKET socket,
        const ikp::Message& first,
        ServerState& server)
    {
        const auto id = first.header.entityId;
        if (id == 0)
        {
            SendResponse(socket, first.header, ikp::MessageType::WorkerResponse,
                ikp::Status::InvalidRequest);
            return;
        }

        WorkerRegistration registration(server, id);
        const auto status = registration.Register()
            ? ikp::Status::Ok : ikp::Status::DuplicateId;

        if (!SendResponse(socket, first.header, ikp::MessageType::WorkerResponse, status) ||
            status != ikp::Status::Ok)
        {
            return;
        }

        registration.MarkReady();

        while (!ikp::ConsoleStop::Requested())
        {
            timeval timeout{};
            timeout.tv_usec = 100000;

            const int ready = WaitForInput(socket, &timeout);
            if (ready == SOCKET_ERROR || ikp::ConsoleStop::Requested())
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

                if (!SendResponse(socket, message.header,
                    ikp::MessageType::WorkerResponse, ikp::Status::InvalidRequest))
                {
                    return;
                }

                continue;
            }

            std::shared_ptr<Job> job;
            {
                std::lock_guard<std::mutex> lock(server.mutex);
                job = std::move(registration.State()->assigned);
            }

            if (!job)
            {
                continue;
            }

            if (!ExecuteJob(socket, server, id, registration, job))
            {
                return;
            }

            {
                std::lock_guard<std::mutex> lock(server.mutex);
                registration.State()->busy = false;
                RequestScheduling(server);
            }
        }
    }

    void HandleConnection(SOCKET socket, ServerState& server)
    {
        try
        {
            if (ikp::ConsoleStop::Requested() || !SetTimeouts(socket))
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
                HandleClient(socket, first, server);
                break;

            case ikp::MessageType::RegisterWorker:
                HandleWorker(socket, first, server);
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
    try
    {
        const ikp::ConsoleStop consoleStop;
        if (!consoleStop.Installed())
        {
            std::cerr << "Could not install the Ctrl+C handler. Error: "
                << GetLastError() << '\n';
            return 1;
        }

        int exitCode = 0;

        {
            ServerState server;
            if (server.winsock.Error() != 0)
            {
                std::cerr << "WSAStartup failed. Error: "
                    << server.winsock.Error() << '\n';
                return 1;
            }

            // Destruction closes the listener, waits for connections,
            // and then stops the scheduler and task pools.
            ikp::ConnectionGroup connections;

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

            server.scheduler = std::thread(RunScheduler, std::ref(server));

            std::cout << "LoadBalancer listening on 127.0.0.1:"
                << ikp::LoadBalancerPort << '\n';
            std::cout << "Scheduler threads: 1, result receiver threads: "
                << ResultThreadCount << ", response sender threads: 1\n";
            std::cout << "Press Ctrl+C to stop LoadBalancer.\n";

            while (!ikp::ConsoleStop::Requested())
            {
                const int ready = WaitForInput(listener.Get(), nullptr);

                if (ikp::ConsoleStop::Requested())
                {
                    break;
                }

                if (ready == SOCKET_ERROR)
                {
                    LogSocketError("select");
                    exitCode = 1;
                    break;
                }

                const SOCKET connection = accept(listener.Get(), nullptr, nullptr);
                if (connection == INVALID_SOCKET)
                {
                    LogSocketError("accept");
                    exitCode = 1;
                    break;
                }

                try
                {
                    connections.Start(connection, [&server](SOCKET socket)
                        {
                            HandleConnection(socket, server);
                        });
                }
                catch (const std::exception& error)
                {
                    std::cerr << "Could not start connection handler: "
                        << error.what() << '\n';
                }
            }

            std::cout << "LoadBalancer stopping. Closing connections...\n";
        }

        std::cout << "LoadBalancer stopped.\n";
        return exitCode;
    }
    catch (const std::exception& error)
    {
        std::cerr << "LoadBalancer failed: " << error.what() << '\n';
        return 1;
    }
}