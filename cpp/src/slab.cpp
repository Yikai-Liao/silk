// SPDX-License-Identifier: MIT
#include <unipar/detail/core.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define UNIPAR_DETAIL_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace unipar::detail {
namespace {

class frame_slab_arena {
    static constexpr std::size_t block_size = 65536;
    static constexpr std::array<std::size_t, 7> sizes{64, 96, 128, 192, 320, 576, 1088};

    struct slot {
        slot* next;
    };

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

    inline static std::atomic<std::uint64_t> next_cache_id_{1};

    struct thread_cache {
        const std::uint64_t id = next_cache_id_.fetch_add(1, std::memory_order_relaxed);
        frame_slab_arena* owner = nullptr;
        std::array<block*, sizes.size()> blocks{};

        ~thread_cache() { retire(); }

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

    static thread_cache& local_cache() noexcept {
        thread_local thread_cache cache;
        return cache;
    }

    static constexpr std::size_t size_class(std::size_t size) noexcept {
        if (size <= 64) return 0;
        if (size <= 96) return 1;
        if (size <= 128) return 2;
        if (size <= 192) return 3;
        if (size <= 320) return 4;
        if (size <= 576) return 5;
        if (size <= 1088) return 6;
        return sizes.size();
    }

    block* acquire_block(std::size_t index) {
        std::lock_guard lock(mutex_);
        if (auto* b = available_[index]) {
            available_[index] = b->next_owned;
            return b;
        }
        auto* b = ::new (::operator new(block_size, std::align_val_t(block_size))) block;
        b->next = blocks_;
        blocks_ = b;
        return b;
    }

    static slot* take_from(block& b, std::size_t slot_bytes) noexcept {
        if (auto* item = b.local) {
            b.local = item->next;
            return item;
        }
        if (b.remote.load(std::memory_order_relaxed) != nullptr) {
            b.local = b.remote.exchange(nullptr, std::memory_order_acquire);
            if (auto* item = b.local) {
                b.local = item->next;
                return item;
            }
        }
        if (b.used + slot_bytes > block_size) return nullptr;
        auto* item = reinterpret_cast<slot*>(reinterpret_cast<std::byte*>(&b) + b.used);
        b.used += slot_bytes;
        return item;
    }

public:
    ~frame_slab_arena() {
        while (auto* b = blocks_) {
            blocks_ = b->next;
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
            __asan_unpoison_memory_region(b, block_size);
#endif
            b->~block();
            ::operator delete(b, std::align_val_t(block_size));
        }
    }

    static frame_slab_arena& instance() {
        static frame_slab_arena arena;
        return arena;
    }

    static void retire_local() noexcept { local_cache().retire(); }

    void* allocate(std::size_t size) {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            return ::operator new(size, std::align_val_t(16));
        }
        const auto slot_bytes = sizes[index];
        auto& local = local_cache();
        local.owner = this;
        auto*& first = local.blocks[index];
        auto* link = &first;
        slot* item = nullptr;
        while (*link) {
            if ((item = take_from(**link, slot_bytes))) break;
            link = &(*link)->next_owned;
        }
        if (!item) {
            do {
                auto* b = acquire_block(index);
                b->owning_cache.store(local.id, std::memory_order_relaxed);
                b->next_owned = first;
                first = b;
                item = take_from(*b, slot_bytes);
            } while (!item);
        } else if (link != &first) {
            auto* b = *link;
            *link = b->next_owned;
            b->next_owned = first;
            first = b;
        }
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
        __asan_unpoison_memory_region(item, slot_bytes);
#endif
        return item;
    }

    static void release(void* address, std::size_t size) noexcept {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            ::operator delete(address, std::align_val_t(16));
            return;
        }
        auto* b = reinterpret_cast<block*>(
            reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t(block_size - 1));
        auto* item = ::new (address) slot;
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
        __asan_poison_memory_region(reinterpret_cast<std::byte*>(address) + sizeof(slot),
                                    sizes[index] - sizeof(slot));
#endif
        if (b->owning_cache.load(std::memory_order_relaxed) == local_cache().id) {
            item->next = b->local;
            b->local = item;
            return;
        }
        auto* head = b->remote.load(std::memory_order_relaxed);
        do {
            item->next = head;
        } while (!b->remote.compare_exchange_weak(
            head, item, std::memory_order_release, std::memory_order_relaxed));
    }
};

} // namespace

UNIPAR_API void* slab_allocate(std::size_t size) {
    return frame_slab_arena::instance().allocate(size);
}

UNIPAR_API void slab_release(void* address, std::size_t size) noexcept {
    frame_slab_arena::release(address, size);
}

UNIPAR_API void slab_retire_thread_cache() noexcept {
    frame_slab_arena::retire_local();
}

} // namespace unipar::detail
