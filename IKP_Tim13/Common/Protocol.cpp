#include "pch.h"
#include "Protocol.h"

#include <cstring>
#include <stdexcept>

namespace ikp
{
    namespace
    {
        constexpr std::uint32_t Magic = 0x494b5001u; // "IKP", protocol version 1.

        void Write32(std::uint8_t* bytes, std::uint32_t value) noexcept
        {
            bytes[0] = static_cast<std::uint8_t>(value >> 24);
            bytes[1] = static_cast<std::uint8_t>(value >> 16);
            bytes[2] = static_cast<std::uint8_t>(value >> 8);
            bytes[3] = static_cast<std::uint8_t>(value);
        }

        std::uint32_t Read32(const std::uint8_t* bytes) noexcept
        {
            return (std::uint32_t{ bytes[0] } << 24) |
                (std::uint32_t{ bytes[1] } << 16) |
                (std::uint32_t{ bytes[2] } << 8) |
                bytes[3];
        }

        std::uint64_t PixelCount(const MessageHeader& header) noexcept
        {
            return std::uint64_t{ header.width } *header.height;
        }

        bool Valid(const MessageHeader& header) noexcept
        {
            if (header.status > Status::InternalError)
            {
                return false;
            }

            const bool empty = header.payloadSize == 0 &&
                header.width == 0 && header.height == 0;
            const bool ok = header.status == Status::Ok;

            switch (header.type)
            {
            case MessageType::Login:
                return ok &&
                    header.width > 0 && header.width <= MaxCredentialBytes &&
                    header.height > 0 && header.height <= MaxCredentialBytes &&
                    header.payloadSize == header.width + header.height;

            case MessageType::Generate:
            case MessageType::AssignGenerate:
                return ok && header.payloadSize == 0 &&
                    PixelCount(header) > 0 &&
                    PixelCount(header) <= MaxImageBytes;

            case MessageType::Retrieve:
            case MessageType::AssignRetrieve:
            case MessageType::RegisterWorker:
            case MessageType::UnregisterWorker:
                return ok && empty;

            case MessageType::LoginResponse:
            case MessageType::WorkerResponse:
                return empty;

            case MessageType::WorkerResult:
            case MessageType::ImageResponse:
                if (!ok)
                {
                    return empty;
                }

                return header.payloadSize > 0 &&
                    header.payloadSize <= MaxImageBytes &&
                    PixelCount(header) == header.payloadSize;
            }

            return false;
        }
    }

    bool EncodeHeader(
        const MessageHeader& header,
        std::uint8_t(&bytes)[HeaderSize]) noexcept
    {
        if (!Valid(header))
        {
            return false;
        }

        Write32(bytes, Magic);
        Write32(bytes + 4, static_cast<std::uint32_t>(header.type));
        Write32(bytes + 8, header.requestId);
        Write32(bytes + 12, header.entityId);
        Write32(bytes + 16, header.width);
        Write32(bytes + 20, header.height);
        Write32(bytes + 24, static_cast<std::uint32_t>(header.status));
        Write32(bytes + 28, header.payloadSize);
        return true;
    }

    bool DecodeHeader(
        const std::uint8_t(&bytes)[HeaderSize],
        MessageHeader& header) noexcept
    {
        if (Read32(bytes) != Magic)
        {
            return false;
        }

        MessageHeader decoded;
        decoded.type = static_cast<MessageType>(Read32(bytes + 4));
        decoded.requestId = Read32(bytes + 8);
        decoded.entityId = Read32(bytes + 12);
        decoded.width = Read32(bytes + 16);
        decoded.height = Read32(bytes + 20);
        decoded.status = static_cast<Status>(Read32(bytes + 24));
        decoded.payloadSize = Read32(bytes + 28);

        if (!Valid(decoded))
        {
            return false;
        }

        header = decoded;
        return true;
    }

    Message MakeLogin(
        std::uint32_t requestId,
        const char* username,
        const char* password)
    {
        const auto usernameSize = username ? std::strlen(username) : 0;
        const auto passwordSize = password ? std::strlen(password) : 0;

        if (usernameSize == 0 || usernameSize > MaxCredentialBytes ||
            passwordSize == 0 || passwordSize > MaxCredentialBytes)
        {
            throw std::invalid_argument("Invalid credential length");
        }

        Message message;
        message.header.requestId = requestId;
        message.header.width = static_cast<std::uint32_t>(usernameSize);
        message.header.height = static_cast<std::uint32_t>(passwordSize);
        message.header.payloadSize = message.header.width + message.header.height;
        message.payload = std::make_unique<std::uint8_t[]>(message.header.payloadSize);

        std::memcpy(message.payload.get(), username, usernameSize);
        std::memcpy(message.payload.get() + usernameSize, password, passwordSize);
        return message;
    }

    bool ReadLogin(
        const Message& message,
        char(&username)[MaxCredentialBytes + 1],
        char(&password)[MaxCredentialBytes + 1]) noexcept
    {
        const auto& header = message.header;

        if (header.type != MessageType::Login || !Valid(header) ||
            !message.payload ||
            std::memchr(message.payload.get(), 0, header.payloadSize))
        {
            return false;
        }

        std::memcpy(username, message.payload.get(), header.width);
        std::memcpy(password, message.payload.get() + header.width, header.height);

        username[header.width] = '\0';
        password[header.height] = '\0';
        return true;
    }
}