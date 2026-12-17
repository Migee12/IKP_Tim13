#include "../Common/Tcp.h"
#include "../Common/IdTable.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <utility>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
    constexpr DWORD IoTimeoutMs = 5000;

    constexpr std::uint32_t RegisterRequestId = 1;
    constexpr std::uint32_t UnregisterRequestId = 2;

    volatile LONG stopRequested = 0;

    BOOL WINAPI HandleConsoleSignal(DWORD signal)
    {
        if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT)
        {
            InterlockedExchange(&stopRequested, 1);
            return TRUE;
        }

        return FALSE;
    }

    bool ShouldStop() noexcept
    {
        return InterlockedCompareExchange(&stopRequested, 0, 0) != 0;
    }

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

    private:
        SOCKET socket_;
    };

    struct Image
    {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::uint32_t size = 0;
        std::unique_ptr<std::uint8_t[]> pixels;
    };

    using ImageStore = ikp::IdTable<Image>;

    bool ReadWorkerId(const char* text, std::uint32_t& id)
    {
        constexpr auto maxId = (std::numeric_limits<std::uint32_t>::max)();
        std::uint32_t value = 0;

        for (const char* digit = text; *digit != '\0'; ++digit)
        {
            if (*digit < '0' || *digit > '9')
            {
                return false;
            }

            const auto number = static_cast<std::uint32_t>(*digit - '0');

            if (value > (maxId - number) / 10)
            {
                return false;
            }

            value = value * 10 + number;
        }

        if (value == 0)
        {
            return false;
        }

        id = value;
        return true;
    }

    bool SetIoTimeouts(SOCKET socket)
    {
        const auto* timeout = reinterpret_cast<const char*>(&IoTimeoutMs);
        const auto size = static_cast<int>(sizeof(IoTimeoutMs));

        return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, timeout, size) != SOCKET_ERROR &&
            setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, timeout, size) != SOCKET_ERROR;
    }

    bool SendLifecycleRequest(
        SOCKET socket,
        ikp::MessageType type,
        std::uint32_t requestId,
        std::uint32_t workerId)
    {
        ikp::Message request;
        request.header.type = type;
        request.header.requestId = requestId;
        request.header.entityId = workerId;

        if (ikp::SendFrame(socket, request) != ikp::IoResult::Ok)
        {
            std::cerr << "Could not send worker lifecycle request.\n";
            return false;
        }

        ikp::Message reply;
        if (ikp::ReceiveFrame(socket, reply) != ikp::IoResult::Ok ||
            reply.header.type != ikp::MessageType::WorkerResponse ||
            reply.header.requestId != requestId ||
            reply.header.entityId != workerId)
        {
            std::cerr << "Did not receive the expected WorkerResponse.\n";
            return false;
        }

        if (reply.header.status != ikp::Status::Ok)
        {
            std::cerr << "LoadBalancer rejected worker request. Status: "
                << static_cast<unsigned>(reply.header.status) << '\n';
            return false;
        }

        return true;
    }

    Image GenerateImage(const ikp::MessageHeader& request, std::mt19937& engine)
    {
        Image image;
        image.width = request.width;
        image.height = request.height;
        // ReceiveFrame has already validated the dimensions and pixel count.
        image.size = image.width * image.height;
        image.pixels = std::make_unique<std::uint8_t[]>(image.size);

        std::uniform_int_distribution<int> color(0, 9);

        for (std::uint32_t i = 0; i < image.size; ++i)
        {
            image.pixels[i] = static_cast<std::uint8_t>(color(engine));
        }

        return image;
    }

    ikp::Message ProcessAssignment(
        const ikp::MessageHeader& request,
        ImageStore& images,
        std::mt19937& engine)
    {
        ikp::Message result;
        result.header.type = ikp::MessageType::WorkerResult;
        result.header.requestId = request.requestId;
        result.header.entityId = request.entityId;

        try
        {
            const Image* image = images.Find(request.entityId);
            const bool generating = request.type == ikp::MessageType::AssignGenerate;
            Image generated;

            if (generating)
            {
                if (image != nullptr)
                {
                    result.header.status = ikp::Status::DuplicateId;
                    return result;
                }

                generated = GenerateImage(request, engine);
                image = &generated;
            }
            else if (image == nullptr)
            {
                result.header.status = ikp::Status::NotFound;
                return result;
            }

            const auto size = image->size;
            const auto width = image->width;
            const auto height = image->height;

            auto payload = std::make_unique<std::uint8_t[]>(size);
            std::memcpy(payload.get(), image->pixels.get(), size);

            if (generating && !images.Insert(request.entityId, std::move(generated)))
            {
                result.header.status = ikp::Status::DuplicateId;
                return result;
            }

            result.header.width = width;
            result.header.height = height;
            result.header.payloadSize = size;
            result.payload = std::move(payload);
        }
        catch (const std::bad_alloc&)
        {
            result.header.status = ikp::Status::InternalError;
        }

        return result;
    }

    bool ProcessAssignments(SOCKET socket, ImageStore& images, std::mt19937& engine)
    {
        while (!ShouldStop())
        {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(socket, &readable);

            // Wake periodically to check for Ctrl+C while waiting for a job.
            timeval wait{};
            wait.tv_usec = 200000;

            const int ready = select(0, &readable, nullptr, nullptr, &wait);

            if (ready == SOCKET_ERROR)
            {
                std::cerr << "select failed. Winsock error: "
                    << WSAGetLastError() << '\n';
                return false;
            }

            if (ready == 0)
            {
                continue;
            }

            ikp::Message request;
            const auto received = ikp::ReceiveFrame(socket, request);

            if (received == ikp::IoResult::Closed)
            {
                std::cerr << "LoadBalancer closed the worker connection.\n";
                return false;
            }

            if (received != ikp::IoResult::Ok)
            {
                std::cerr << "Could not receive a complete assignment.\n";
                return false;
            }

            const auto type = request.header.type;
            if (type != ikp::MessageType::AssignGenerate &&
                type != ikp::MessageType::AssignRetrieve)
            {
                std::cerr << "Unexpected message on the worker connection.\n";
                return false;
            }

            auto result = ProcessAssignment(request.header, images, engine);

            if (ikp::SendFrame(socket, result) != ikp::IoResult::Ok)
            {
                std::cerr << "Could not send WorkerResult.\n";
                return false;
            }

            std::cout << "Request " << result.header.requestId
                << ", image " << result.header.entityId
                << ", status " << static_cast<unsigned>(result.header.status)
                << '\n';
        }

        return true;
    }

    int RunWorker(std::uint32_t workerId)
    {
        ikp::WinsockSession winsock;
        if (winsock.Error() != 0)
        {
            std::cerr << "WSAStartup failed. Error: " << winsock.Error() << '\n';
            return 1;
        }

        const SocketHandle connection(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
        if (connection.Get() == INVALID_SOCKET)
        {
            std::cerr << "socket failed. Winsock error: " << WSAGetLastError() << '\n';
            return 1;
        }

        if (!SetIoTimeouts(connection.Get()))
        {
            std::cerr << "setsockopt failed. Winsock error: " << WSAGetLastError() << '\n';
            return 1;
        }

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(ikp::LoadBalancerPort);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (connect(connection.Get(), reinterpret_cast<const sockaddr*>(&address),
            static_cast<int>(sizeof(address))) == SOCKET_ERROR)
        {
            std::cerr << "Could not connect to 127.0.0.1:"
                << ikp::LoadBalancerPort << ". Winsock error: "
                << WSAGetLastError() << '\n';
            return 1;
        }

        ImageStore images;
        std::mt19937 engine(workerId);

        if (!SendLifecycleRequest(connection.Get(), ikp::MessageType::RegisterWorker,
            RegisterRequestId, workerId))
        {
            return 1;
        }

        std::cout << "Worker " << workerId << " registered. Waiting for assignments.\n";

        if (!ProcessAssignments(connection.Get(), images, engine))
        {
            return 1;
        }

        if (!SendLifecycleRequest(connection.Get(), ikp::MessageType::UnregisterWorker,
            UnregisterRequestId, workerId))
        {
            return 1;
        }

        std::cout << "Worker " << workerId << " unregistered.\n";
        return 0;
    }
}

int main(int argc, char* argv[])
{
    std::uint32_t workerId = 0;

    if (argc != 2 || !ReadWorkerId(argv[1], workerId))
    {
        std::cerr << "Usage: Worker.exe <positive-worker-id>\n";
        return 1;
    }

    if (!SetConsoleCtrlHandler(HandleConsoleSignal, TRUE))
    {
        std::cerr << "Could not install the Ctrl+C handler. Error: "
            << GetLastError() << '\n';
        return 1;
    }

    try
    {
        return RunWorker(workerId);
    }
    catch (const std::bad_alloc&)
    {
        std::cerr << "Worker ran out of memory.\n";
        return 1;
    }
}