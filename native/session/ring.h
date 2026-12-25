// A ring between one writing and one reading thread. No lock, no allocation: Push on a full ring fails and counts the loss.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#pragma warning(push)
#pragma warning(disable: 4324)      // padding is what the alignment is for: writer and reader on cache lines of their own
namespace session
{
template <typename T, size_t Capacity>
class Ring
{
    static_assert((Capacity & (Capacity - 1)) == 0, "a power of two");
    static_assert(std::is_trivially_copyable_v<T>);

public:
    // The writer: the place of the next entry, or null when the ring is full. Commit publishes it.
    T* Claim()
    {
        const uint64_t at = written_.load(std::memory_order_relaxed);
        if (at - readSeen_ >= Capacity)
        {
            readSeen_ = read_.load(std::memory_order_acquire);
            if (at - readSeen_ >= Capacity)
            {
                lost_.fetch_add(1, std::memory_order_relaxed);
                return nullptr;
            }
        }
        return &slots_[at & (Capacity - 1)];
    }
    void Commit() { written_.store(written_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

    bool Push(const T& value)
    {
        T* slot = Claim();
        if (!slot) return false;
        *slot = value;
        Commit();
        return true;
    }

    // The reader: the oldest entry, or null. It stays valid until Pop.
    const T* Front() const
    {
        const uint64_t at = read_.load(std::memory_order_relaxed);
        return at == written_.load(std::memory_order_acquire) ? nullptr : &slots_[at & (Capacity - 1)];
    }
    void Pop() { read_.store(read_.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

    uint64_t Lost() const { return lost_.load(std::memory_order_relaxed); }

private:
    alignas(64) std::atomic<uint64_t> written_{ 0 };
    uint64_t readSeen_ = 0;                     // writer only
    alignas(64) std::atomic<uint64_t> read_{ 0 };
    alignas(64) std::atomic<uint64_t> lost_{ 0 };
    T slots_[Capacity];
};
}
#pragma warning(pop)
