#pragma once

#include "../Common/FifoQueue.h"

#include <condition_variable>
#include <cstddef>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

namespace ikp
{
    template <std::size_t ThreadCount>
    class TaskPool
    {
        static_assert(ThreadCount > 0, "A task pool needs at least one thread.");

    public:
        TaskPool()
        {
            try
            {
                for (auto& thread : threads_)
                {
                    thread = std::thread(&TaskPool::Run, this);
                }
            }
            catch (...)
            {
                Stop();
                throw;
            }
        }

        TaskPool(const TaskPool&) = delete;
        TaskPool& operator=(const TaskPool&) = delete;

        ~TaskPool()
        {
            Stop();
        }

        template <typename Function>
        auto Submit(Function function) -> std::future<decltype(function())>
        {
            std::packaged_task<decltype(function())()> work(std::move(function));
            auto result = work.get_future();

            std::packaged_task<void()> task(
                [work = std::move(work)]() mutable { work(); });

            {
                std::lock_guard<std::mutex> lock(mutex_);
                tasks_.Push(std::move(task));
            }

            ready_.notify_one();
            return result;
        }

    private:
        void Run()
        {
            for (;;)
            {
                std::packaged_task<void()> task;

                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    ready_.wait(lock, [this] { return stopping_ || !tasks_.Empty(); });

                    if (!tasks_.TryPop(task))
                    {
                        return;
                    }
                }

                task();
            }
        }

        void Stop()
        {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stopping_ = true;
            }

            ready_.notify_all();

            for (auto& thread : threads_)
            {
                if (thread.joinable())
                {
                    thread.join();
                }
            }
        }

        std::mutex mutex_;
        std::condition_variable ready_;
        FifoQueue<std::packaged_task<void()>> tasks_;
        bool stopping_ = false;
        std::thread threads_[ThreadCount];
    };
}