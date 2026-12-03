#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SILK_DETAIL_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace silk::detail {

class frame_slab {
    static constexpr std::size_t block_size = 65536;
    static constexpr std::array<std::size_t, 5> sizes{96, 192, 320, 576, 1088};
    struct slot { slot* next; };

    struct alignas(64) block {
        std::atomic<slot*> remote{nullptr};
        std::atomic<std::uint64_t> owning_cache{0};
        block* next = nullptr;
        block* next_owned = nullptr;
        slot* local = nullptr;
        std::size_t used = sizeof(block);
    };
    static_assert(sizeof(block) == 64);

    std::mutex mutex_;
    block* blocks_ = nullptr;
    std::array<block*, sizes.size()> available_{};

    inline static std::atomic<std::uint64_t> next_cache_id{1};

    struct cache {
        const std::uint64_t id = next_cache_id.fetch_add(1, std::memory_order_relaxed);
        frame_slab* owner = nullptr;
        std::array<block*, sizes.size()> blocks{};
        ~cache() { retire(); }
        void retire() noexcept {
            if (!owner) return;
            std::lock_guard lock(owner->mutex_);
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                while (auto* b = blocks[i]) {
                    blocks[i] = b->next_owned;
                    b->owning_cache.store(0, std::memory_order_relaxed);
                    b->next_owned = owner->available_[i];
                    owner->available_[i] = b;
                }
            }
            owner = nullptr;
        }
    };

    static cache& local_cache() {
        thread_local cache local;
        return local;
    }

    static std::size_t size_class(std::size_t size) noexcept {
        std::size_t index = 0;
        while (index < sizes.size() && size > sizes[index]) ++index;
        return index;
    }

    block* acquire(std::size_t index) {
        std::lock_guard lock(mutex_);
        if (auto* b = available_[index]) {
            available_[index] = b->next_owned;
            return b;
        }
        auto* b = new (::operator new(block_size, std::align_val_t(block_size))) block;
        b->next = blocks_;
        blocks_ = b;
        return b;
    }

    static slot* take(block& b, std::size_t size) {
        if (!b.local) b.local = b.remote.exchange(nullptr, std::memory_order_acquire);
        if (auto* item = b.local) {
            b.local = item->next;
            return item;
        }
        if (b.used + size > block_size) return nullptr;
        auto* item = reinterpret_cast<slot*>(reinterpret_cast<std::byte*>(&b) + b.used);
        b.used += size;
        return item;
    }

public:
    ~frame_slab() {
        while (auto* b = blocks_) {
            blocks_ = b->next;
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
            __asan_unpoison_memory_region(b, block_size);
#endif
            b->~block();
            ::operator delete(b, std::align_val_t(block_size));
        }
    }

    static frame_slab& instance() {
        static frame_slab arena;
        return arena;
    }

    static void retire_cache() noexcept { local_cache().retire(); }

    void* allocate(std::size_t size) {
        const auto index = size_class(size);
        if (index == sizes.size()) return ::operator new(size, std::align_val_t(32));
        auto& local = local_cache();
        local.owner = this;
        auto*& first = local.blocks[index];
        auto* link = &first;
        slot* item = nullptr;
        while (*link) {
            if ((item = take(**link, sizes[index]))) break;
            link = &(*link)->next_owned;
        }
        if (!item) {
            do {
                auto* b = acquire(index);
                b->owning_cache.store(local.id, std::memory_order_relaxed);
                b->next_owned = first;
                first = b;
                item = take(*b, sizes[index]);
            } while (!item);
        } else if (link != &first) {
            auto* b = *link;
            *link = b->next_owned;
            b->next_owned = first;
            first = b;
        }
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
        __asan_unpoison_memory_region(item, sizes[index]);
#endif
        return item;
    }

    static void release(void* address, std::size_t size) noexcept {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            ::operator delete(address, std::align_val_t(32));
            return;
        }
        auto* b = reinterpret_cast<block*>(reinterpret_cast<std::uintptr_t>(address)
                                          & ~std::uintptr_t(block_size - 1));
        auto* item = ::new (address) slot;
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
        __asan_poison_memory_region(reinterpret_cast<std::byte*>(address) + sizeof(slot),
                                    sizes[index] - sizeof(slot));
#endif
        if (b->owning_cache.load(std::memory_order_relaxed) == local_cache().id) {
            item->next = b->local;
            b->local = item;
            return;
        }
        // Only the current owner drains this list. A cross-thread free can
        // publish after its original owner exits.
        auto* head = b->remote.load(std::memory_order_relaxed);
        do { item->next = head; }
        while (!b->remote.compare_exchange_weak(head, item, std::memory_order_release,
                                                 std::memory_order_relaxed));
    }
};

} // namespace silk::detail
