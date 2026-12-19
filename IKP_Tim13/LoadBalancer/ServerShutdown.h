#pragma once

#include <winsock2.h>
#include <windows.h>

#include <condition_variable>
#include <mutex>
#include <thread>

namespace ikp
{
    class ConsoleStop
    {
    public:
        ConsoleStop() noexcept
            : installed_(SetConsoleCtrlHandler(HandleSignal, TRUE) != FALSE)
        {
        }

        ConsoleStop(const ConsoleStop&) = delete;
        ConsoleStop& operator=(const ConsoleStop&) = delete;

        ~ConsoleStop()
        {
            if (installed_)
            {
                SetConsoleCtrlHandler(HandleSignal, FALSE);
            }
        }

        bool Installed() const noexcept
        {
            return installed_;
        }

        static bool Requested() noexcept
        {
            return InterlockedCompareExchange(&Flag(), 0, 0) != 0;
        }

    private:
        static volatile LONG& Flag() noexcept
        {
            static volatile LONG requested = 0;
            return requested;
        }

        static BOOL WINAPI HandleSignal(DWORD signal) noexcept
        {
            if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT)
            {
                InterlockedExchange(&Flag(), 1);
                return TRUE;
            }

            return FALSE;
        }

        bool installed_;
    };

    class ConnectionGroup
    {
    private:
        struct Connection
        {
            SOCKET socket;
            Connection* next;
        };

    public:
        ConnectionGroup() = default;
        ConnectionGroup(const ConnectionGroup&) = delete;
        ConnectionGroup& operator=(const ConnectionGroup&) = delete;

        ~ConnectionGroup()
        {
            std::unique_lock<std::mutex> lock(mutex_);

            for (auto* connection = first_; connection; connection = connection->next)
            {
                shutdown(connection->socket, SD_BOTH);
            }

            finished_.wait(lock, [this] { return first_ == nullptr; });
        }

        // Called by the listener thread. Takes ownership of the socket.
        template <typename Handler>
        void Start(SOCKET socket, Handler handler)
        {
            Connection* connection = nullptr;

            try
            {
                std::lock_guard<std::mutex> lock(mutex_);
                connection = new Connection{ socket, first_ };
                first_ = connection;
            }
            catch (...)
            {
                closesocket(socket);
                throw;
            }

            std::thread thread;

            try
            {
                thread = std::thread([this, connection, handler]()
                    {
                        try
                        {
                            handler(connection->socket);
                        }
                        catch (...)
                        {
                            Finish(connection);
                            return;
                        }

                        Finish(connection);
                    });
            }
            catch (...)
            {
                Finish(connection);
                throw;
            }

            thread.detach();
        }

    private:
        void Finish(Connection* connection)
        {
            std::lock_guard<std::mutex> lock(mutex_);

            auto link = &first_;
            while (*link != connection)
            {
                link = &(*link)->next;
            }

            *link = connection->next;
            closesocket(connection->socket);
            delete connection;
            finished_.notify_one();
        }

        std::mutex mutex_;
        std::condition_variable finished_;
        Connection* first_ = nullptr;
    };
}