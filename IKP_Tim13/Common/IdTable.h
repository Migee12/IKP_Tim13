#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>

namespace ikp
{
    // Callers synchronize shared access to the table.
    template <typename T>
    class IdTable
    {
    private:
        struct Entry
        {
            std::uint32_t id;
            T value;
            Entry* next;
        };

        static constexpr std::size_t InitialCapacity = 16;

        std::size_t capacity_ = InitialCapacity;
        Entry** buckets_ = new Entry * [InitialCapacity] {};
        std::size_t size_ = 0;

        static std::size_t Bucket(
            std::uint32_t id, std::size_t capacity) noexcept
        {
            id ^= id >> 16;
            id *= 0x7feb352du;
            id ^= id >> 15;
            return id % capacity;
        }

        void Grow()
        {
            const auto newCapacity = capacity_ * 2;
            auto newBuckets = new Entry * [newCapacity] {};

            for (std::size_t i = 0; i < capacity_; ++i)
            {
                auto entry = buckets_[i];

                while (entry != nullptr)
                {
                    auto next = entry->next;
                    const auto index = Bucket(entry->id, newCapacity);
                    entry->next = newBuckets[index];
                    newBuckets[index] = entry;
                    entry = next;
                }
            }

            delete[] buckets_;
            buckets_ = newBuckets;
            capacity_ = newCapacity;
        }

    public:
        IdTable() = default;

        IdTable(const IdTable&) = delete;
        IdTable& operator=(const IdTable&) = delete;

        ~IdTable()
        {
            Clear();
            delete[] buckets_;
        }

        const T* Find(std::uint32_t id) const noexcept
        {
            auto entry = buckets_[Bucket(id, capacity_)];

            while (entry != nullptr)
            {
                if (entry->id == id)
                {
                    return &entry->value;
                }

                entry = entry->next;
            }

            return nullptr;
        }

        T* Find(std::uint32_t id) noexcept
        {
            return const_cast<T*>(
                static_cast<const IdTable&>(*this).Find(id));
        }

        // Returns false if the ID already exists.
        bool Insert(std::uint32_t id, T value)
        {
            if (Find(id) != nullptr)
            {
                return false;
            }

            if (size_ == capacity_)
            {
                Grow();
            }

            const auto index = Bucket(id, capacity_);
            buckets_[index] = new Entry{ id, std::move(value), buckets_[index] };
            ++size_;
            return true;
        }

        bool Erase(std::uint32_t id)
        {
            auto link = &buckets_[Bucket(id, capacity_)];

            while (*link != nullptr)
            {
                auto entry = *link;

                if (entry->id == id)
                {
                    *link = entry->next;
                    delete entry;
                    --size_;
                    return true;
                }

                link = &entry->next;
            }

            return false;
        }

        std::size_t Size() const noexcept
        {
            return size_;
        }

        void Clear() noexcept
        {
            for (std::size_t i = 0; i < capacity_; ++i)
            {
                while (buckets_[i] != nullptr)
                {
                    auto entry = buckets_[i];
                    buckets_[i] = entry->next;
                    delete entry;
                }
            }

            size_ = 0;
        }
    };
}