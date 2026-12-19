#include "../Common/Tcp.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>

#pragma comment(lib, "Ws2_32.lib")

namespace
{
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

    template <std::size_t Size>
    bool ReadLine(const char* prompt, char(&text)[Size])
    {
        std::cout << prompt;

        while (!std::cin.getline(text, static_cast<std::streamsize>(Size)))
        {
            if (std::cin.eof() || std::cin.bad())
            {
                return false;
            }

            std::cin.clear();
            std::cin.ignore((std::numeric_limits<std::streamsize>::max)(), '\n');
            std::cout << "Input is too long. " << prompt;
        }

        return true;
    }

    bool ParseUnsigned(const char* text, std::uint32_t& value) noexcept
    {
        if (*text == '\0')
        {
            return false;
        }

        constexpr auto maxValue = (std::numeric_limits<std::uint32_t>::max)();
        std::uint32_t result = 0;

        for (const char* digit = text; *digit != '\0'; ++digit)
        {
            if (*digit < '0' || *digit > '9')
            {
                return false;
            }

            const auto number = static_cast<std::uint32_t>(*digit - '0');
            if (result > (maxValue - number) / 10)
            {
                return false;
            }

            result = result * 10 + number;
        }

        value = result;
        return true;
    }

    bool ReadNumber(const char* prompt, std::uint32_t& value)
    {
        char text[32];

        while (ReadLine(prompt, text))
        {
            if (ParseUnsigned(text, value))
            {
                return true;
            }

            std::cout << "Enter a whole number between 0 and 4294967295.\n";
        }

        return false;
    }

    const char* StatusText(ikp::Status status) noexcept
    {
        switch (status)
        {
        case ikp::Status::Ok:
            return "Success";

        case ikp::Status::InvalidCredentials:
            return "Invalid username or password";

        case ikp::Status::InvalidRequest:
            return "Invalid request";

        case ikp::Status::NotFound:
            return "Image not found";

        case ikp::Status::DuplicateId:
            return "This image ID already exists";

        case ikp::Status::WorkerUnavailable:
            return "Worker or image unavailable";

        case ikp::Status::InternalError:
            return "Internal error";
        }

        return "Unknown status";
    }

    bool Exchange(
        SOCKET socket,
        const ikp::Message& request,
        ikp::MessageType expectedType,
        ikp::Message& response)
    {
        if (ikp::SendFrame(socket, request) != ikp::IoResult::Ok)
        {
            std::cerr << "Could not send the request.\n";
            return false;
        }

        if (ikp::ReceiveFrame(socket, response) != ikp::IoResult::Ok)
        {
            std::cerr << "Could not receive a complete response from LoadBalancer.\n";
            return false;
        }

        if (response.header.type != expectedType ||
            response.header.requestId != request.header.requestId ||
            response.header.entityId != request.header.entityId)
        {
            std::cerr << "LoadBalancer returned an unexpected response.\n";
            return false;
        }

        return true;
    }

    void ShowImage(const ikp::Message& response)
    {
        constexpr std::uint32_t maxPreviewWidth = 32;
        constexpr std::uint32_t maxPreviewHeight = 16;

        const auto& header = response.header;
        const auto previewWidth = header.width < maxPreviewWidth
            ? header.width : maxPreviewWidth;
        const auto previewHeight = header.height < maxPreviewHeight
            ? header.height : maxPreviewHeight;

        std::cout << "Image " << header.entityId << " (" << header.width
            << " x " << header.height << ")\n";

        if (previewWidth < header.width || previewHeight < header.height)
        {
            std::cout << "Top-left preview: " << previewWidth
                << " x " << previewHeight << '\n';
        }

        for (std::uint32_t row = 0; row < previewHeight; ++row)
        {
            for (std::uint32_t column = 0; column < previewWidth; ++column)
            {
                const auto index = row * header.width + column;
                std::cout << static_cast<unsigned>(response.payload[index]) << ' ';
            }

            std::cout << '\n';
        }
    }

    int RunSession(SOCKET socket, const ikp::Message& login)
    {
        ikp::Message loginResponse;
        if (!Exchange(socket, login, ikp::MessageType::LoginResponse, loginResponse))
        {
            return 1;
        }

        if (loginResponse.header.status != ikp::Status::Ok)
        {
            std::cerr << "Login failed: "
                << StatusText(loginResponse.header.status) << '\n';
            return 1;
        }

        std::cout << "Login successful.\n";
        std::uint32_t nextRequestId = 2;

        for (;;)
        {
            std::cout << "\n1. Generate image\n"
                << "2. Retrieve image\n"
                << "0. Exit\n";

            std::uint32_t choice = 0;
            if (!ReadNumber("Choice: ", choice) || choice == 0)
            {
                return 0;
            }

            if (choice != 1 && choice != 2)
            {
                std::cout << "Choose 0, 1 or 2.\n";
                continue;
            }

            ikp::Message request;
            if (!ReadNumber("Image ID: ", request.header.entityId))
            {
                return 0;
            }

            if (choice == 1)
            {
                request.header.type = ikp::MessageType::Generate;

                if (!ReadNumber("Width: ", request.header.width) ||
                    !ReadNumber("Height: ", request.header.height))
                {
                    return 0;
                }

                const auto pixels = std::uint64_t{ request.header.width } *
                    request.header.height;

                if (pixels == 0 || pixels > ikp::MaxImageBytes)
                {
                    std::cout << "Use positive dimensions and at most "
                        << ikp::MaxImageBytes << " pixels.\n";
                    continue;
                }
            }
            else
            {
                request.header.type = ikp::MessageType::Retrieve;
            }

            request.header.requestId = nextRequestId++;

            ikp::Message response;
            if (!Exchange(socket, request, ikp::MessageType::ImageResponse, response))
            {
                return 1;
            }

            if (response.header.status == ikp::Status::Ok)
            {
                ShowImage(response);
            }
            else
            {
                std::cout << StatusText(response.header.status) << '\n';
            }
        }
    }

    int RunUser()
    {
        char username[ikp::MaxCredentialBytes + 1]{};
        char password[ikp::MaxCredentialBytes + 1]{};

        if (!ReadLine("Username: ", username) ||
            !ReadLine("Password: ", password))
        {
            return 0;
        }

        if (username[0] == '\0' || password[0] == '\0')
        {
            std::cerr << "Username and password are required.\n";
            return 1;
        }

        const auto login = ikp::MakeLogin(1, username, password);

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

        return RunSession(connection.Get(), login);
    }
}

int main()
{
    try
    {
        return RunUser();
    }
    catch (const std::exception& error)
    {
        std::cerr << "User failed: " << error.what() << '\n';
        return 1;
    }
}