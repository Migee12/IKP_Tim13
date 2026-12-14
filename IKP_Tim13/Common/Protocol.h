#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace ikp
{
    constexpr std::uint16_t LoadBalancerPort = 5059;
    constexpr std::uint32_t MaxImageBytes = 16u * 1024u * 1024u;
    constexpr std::uint32_t MaxCredentialBytes = 128;
    constexpr std::size_t HeaderSize = 32;

    enum class MessageType : std::uint32_t
    {
        Login = 1,
        LoginResponse,
        Generate,
        Retrieve,
        RegisterWorker,
        UnregisterWorker,
        WorkerResponse,
        AssignGenerate,
        AssignRetrieve,
        WorkerResult,
        ImageResponse
    };

    enum class Status : std::uint32_t
    {
        Ok = 0,
        InvalidCredentials,
        InvalidRequest,
        NotFound,
        DuplicateId,
        WorkerUnavailable,
        InternalError
    };

    struct MessageHeader
    {
        MessageType type = MessageType::Login;
        std::uint32_t requestId = 0;
        std::uint32_t entityId = 0; // Image ID or worker ID, depending on type.
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        Status status = Status::Ok;
        std::uint32_t payloadSize = 0;
    };

    struct Message
    {
        MessageHeader header;
        std::unique_ptr<std::uint8_t[]> payload;
    };

    bool EncodeHeader(
        const MessageHeader& header,
        std::uint8_t(&bytes)[HeaderSize]) noexcept;

    bool DecodeHeader(
        const std::uint8_t(&bytes)[HeaderSize],
        MessageHeader& header) noexcept;

    Message MakeLogin(
        std::uint32_t requestId,
        const char* username,
        const char* password);

    bool ReadLogin(
        const Message& message,
        char(&username)[MaxCredentialBytes + 1],
        char(&password)[MaxCredentialBytes + 1]) noexcept;
}
