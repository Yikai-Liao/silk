#pragma once

#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace silk::detail {

class uring {
    struct mapping {
        void* address = MAP_FAILED;
        std::size_t size = 0;

        bool open(int fd, std::size_t bytes, off_t offset) noexcept {
            size = bytes;
            address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
            return address != MAP_FAILED;
        }
        ~mapping() { if (address != MAP_FAILED) ::munmap(address, size); }

        template<class T>
        T* at(unsigned offset) const noexcept {
            return reinterpret_cast<T*>(static_cast<std::byte*>(address) + offset);
        }
    };

    int fd_ = -1;
    mapping sq_ring_;
    mapping cq_ring_;
    mapping submissions_;
    unsigned* sq_head_ = nullptr;
    unsigned* sq_tail_ = nullptr;
    unsigned* sq_mask_ = nullptr;
    unsigned* sq_flags_ = nullptr;
    unsigned* sq_array_ = nullptr;
    unsigned* cq_head_ = nullptr;
    unsigned* cq_tail_ = nullptr;
    unsigned* cq_mask_ = nullptr;
    io_uring_cqe* cqes_ = nullptr;
    unsigned written_ = 0;
    unsigned entered_ = 0;
    unsigned capacity_ = 0;
    bool cooperative_ = false;

    static unsigned acquire(unsigned* value) noexcept {
        return std::atomic_ref<unsigned>(*value).load(std::memory_order_acquire);
    }
    static void publish(unsigned* value, unsigned next) noexcept {
        std::atomic_ref<unsigned>(*value).store(next, std::memory_order_release);
    }

public:
    uring() noexcept {
        io_uring_params p{};
#if defined(IORING_SETUP_COOP_TASKRUN) && defined(IORING_SETUP_TASKRUN_FLAG)
        p.flags = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
#if defined(IORING_SETUP_NO_SQARRAY)
        p.flags |= IORING_SETUP_NO_SQARRAY;
#endif
        fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
#if defined(IORING_SETUP_NO_SQARRAY)
        if (fd_ < 0 && errno == EINVAL) {
            p = {};
            p.flags = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
            fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
        }
#endif
        cooperative_ = fd_ >= 0;
#endif
        if (fd_ < 0) {
            p = {};
            fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
        }
        if (fd_ < 0) return;
        const auto sq_bytes = p.sq_off.array ? p.sq_off.array + p.sq_entries * sizeof(unsigned) :
                                              p.sq_off.dropped + sizeof(unsigned);
        const auto cq_bytes = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
        const bool shared = (p.features & IORING_FEAT_SINGLE_MMAP) != 0;
        if (!(p.features & IORING_FEAT_EXT_ARG) ||
            !sq_ring_.open(fd_, shared && cq_bytes > sq_bytes ? cq_bytes : sq_bytes,
                           IORING_OFF_SQ_RING) ||
            (!shared && !cq_ring_.open(fd_, cq_bytes, IORING_OFF_CQ_RING)) ||
            !submissions_.open(fd_, p.sq_entries * sizeof(io_uring_sqe), IORING_OFF_SQES)) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        auto& cq = shared ? sq_ring_ : cq_ring_;
        sq_head_ = sq_ring_.at<unsigned>(p.sq_off.head);
        sq_tail_ = sq_ring_.at<unsigned>(p.sq_off.tail);
        sq_mask_ = sq_ring_.at<unsigned>(p.sq_off.ring_mask);
        sq_flags_ = sq_ring_.at<unsigned>(p.sq_off.flags);
        if (p.sq_off.array) sq_array_ = sq_ring_.at<unsigned>(p.sq_off.array);
        cq_head_ = cq.at<unsigned>(p.cq_off.head);
        cq_tail_ = cq.at<unsigned>(p.cq_off.tail);
        cq_mask_ = cq.at<unsigned>(p.cq_off.ring_mask);
        cqes_ = cq.at<io_uring_cqe>(p.cq_off.cqes);
        capacity_ = p.sq_entries;
    }

    ~uring() {
        if (fd_ < 0) return;
        ::close(fd_);
    }
    uring(const uring&) = delete;
    [[nodiscard]] bool available() const noexcept { return fd_ >= 0; }

    io_uring_sqe* stage() noexcept {
        if (written_ - acquire(sq_head_) >= capacity_) return nullptr;
        const auto index = written_++ & *sq_mask_;
        if (sq_array_) sq_array_[index] = index;
        auto* sqe = submissions_.at<io_uring_sqe>(0) + index;
        std::memset(sqe, 0, sizeof(*sqe));
        return sqe;
    }

    [[nodiscard]] bool supports_poll_first() const noexcept { return cooperative_; }

    [[nodiscard]] bool kernel_work() const noexcept {
#if defined(IORING_SQ_TASKRUN)
        if (cooperative_) return acquire(sq_flags_) & IORING_SQ_TASKRUN;
#endif
        return false;
    }

    [[nodiscard]] bool ready() const noexcept {
        return acquire(cq_tail_) != acquire(cq_head_);
    }

    template<class Done>
    void drain(Done&& done) {
        auto head = std::atomic_ref<unsigned>(*cq_head_).load(std::memory_order_relaxed);
        const auto tail = acquire(cq_tail_);
        while (head != tail) {
            const auto completion = cqes_[head & *cq_mask_];
            if (!done(completion.user_data, completion.res)) break;
            ++head;
        }
        publish(cq_head_, head);
    }

    // EXT_ARG consumes the timeout during the syscall. No SQE references it.
    int enter(std::chrono::nanoseconds delay) noexcept {
        publish(sq_tail_, written_);
        const bool service = kernel_work();
        unsigned flags = service ? IORING_ENTER_GETEVENTS : 0u;
        io_uring_getevents_arg arg{};
        __kernel_timespec timeout{};
        const bool blocking = delay != std::chrono::nanoseconds::zero();
        if (blocking) {
            flags = IORING_ENTER_GETEVENTS;
            if (delay != std::chrono::nanoseconds::max()) {
                flags |= IORING_ENTER_EXT_ARG;
                const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(delay);
                timeout.tv_sec = seconds.count();
                timeout.tv_nsec = (delay - seconds).count();
                arg.ts = static_cast<__u64>(reinterpret_cast<std::uintptr_t>(&timeout));
            }
        }
        if (entered_ == written_ && !blocking && !service) return 0;
        const auto status = ::syscall(SYS_io_uring_enter, fd_, written_ - entered_,
                                      blocking ? 1u : 0u, flags,
                                      flags & IORING_ENTER_EXT_ARG ? &arg : nullptr,
                                      flags & IORING_ENTER_EXT_ARG ? sizeof(arg) : 0u);
        if (status >= 0) entered_ += static_cast<unsigned>(status);
        else entered_ = acquire(sq_head_);
        return status < 0 ? -errno : 0;
    }
};

} // namespace silk::detail
#endif
