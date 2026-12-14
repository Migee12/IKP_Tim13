#pragma once

#include <cstddef>
#include <utility>

namespace ikp
{
    template <typename T>
    class FifoQueue
    {
    private:
        struct Node
        {
            explicit Node(T&& item)
                : value(std::move(item))
            {
            }

            T value;
            Node* next = nullptr;
        };

        Node* head_ = nullptr;
        Node* tail_ = nullptr;
        std::size_t size_ = 0;

    public:
        FifoQueue() = default;

        FifoQueue(const FifoQueue&) = delete;
        FifoQueue& operator=(const FifoQueue&) = delete;

        ~FifoQueue()
        {
            Clear();
        }

        void Push(T value)
        {
            Node* node = new Node(std::move(value));

            if (tail_ == nullptr)
            {
                head_ = node;
            }
            else
            {
                tail_->next = node;
            }

            tail_ = node;
            ++size_;
        }

        // If the queue is empty, value is left unchanged.
        bool TryPop(T& value)
        {
            if (head_ == nullptr)
            {
                return false;
            }

            value = std::move(head_->value);
            RemoveFront();
            return true;
        }

        bool Empty() const noexcept
        {
            return head_ == nullptr;
        }

        std::size_t Size() const noexcept
        {
            return size_;
        }

        void Clear() noexcept
        {
            while (head_ != nullptr)
            {
                RemoveFront();
            }
        }

    private:
        void RemoveFront() noexcept
        {
            Node* node = head_;
            head_ = node->next;

            if (head_ == nullptr)
            {
                tail_ = nullptr;
            }

            delete node;
            --size_;
        }
    };
}
