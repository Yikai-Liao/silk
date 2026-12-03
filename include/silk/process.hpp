#pragma once

#include "io.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#if !defined(_WIN32)
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace silk {

// Specialize only for trivially copyable records whose members are all
// address independent and whose representation is valid in the same binary.
template<class T>
inline constexpr bool enable_shm_type = false;

template<class T>
concept shm_safe = !std::is_reference_v<T> && !std::is_pointer_v<T> &&
    std::is_trivially_copyable_v<std::remove_cv_t<T>> &&
    (std::is_arithmetic_v<std::remove_cv_t<T>> || std::is_enum_v<std::remove_cv_t<T>> ||
     enable_shm_type<std::remove_cv_t<T>>);

namespace detail {

using shm_name = std::array<char, 64>;

class shared_region {
    void* address_ = nullptr;
    std::size_t size_ = 0;
    bool creator_ = false;
#if defined(_WIN32)
    HANDLE mapping_ = nullptr;
#endif

public:
    shm_name name{};

    shared_region() = default;
    shared_region(const shared_region&) = delete;

    ~shared_region() {
#if defined(_WIN32)
        if (address_) UnmapViewOfFile(address_);
        if (mapping_) CloseHandle(mapping_);
#else
        if (address_) ::munmap(address_, size_);
        if (creator_) ::shm_unlink(name.data());
#endif
    }

    bool create(std::size_t bytes) {
        static std::atomic<unsigned long long> number{0};
#if defined(_WIN32)
        auto key = std::string("Local\\silk-") + std::to_string(GetCurrentProcessId());
#else
        auto key = std::string("/silk-") + std::to_string(::getpid());
#endif
        key += "-" + std::to_string(clock::now().time_since_epoch().count()) +
            "-" + std::to_string(number.fetch_add(1, std::memory_order_relaxed));
        std::copy(key.begin(), key.end(), name.begin());
        size_ = bytes;
#if defined(_WIN32)
        const auto total = static_cast<std::uint64_t>(bytes);
        mapping_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                      static_cast<DWORD>(total >> 32), static_cast<DWORD>(total),
                                      name.data());
        if (!mapping_ || GetLastError() == ERROR_ALREADY_EXISTS) return false;
        address_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
#else
        const int fd = ::shm_open(name.data(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd == -1) return false;
        creator_ = true;
        if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
            auto* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr != MAP_FAILED) address_ = ptr;
        }
        ::close(fd);
#endif
        return address_ != nullptr;
    }

    bool open(shm_name key, std::size_t minimum = 1) {
        name = key;
#if defined(_WIN32)
        mapping_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.data());
        if (!mapping_) return false;
        address_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        MEMORY_BASIC_INFORMATION info{};
        if (address_ && VirtualQuery(address_, &info, sizeof(info))) size_ = info.RegionSize;
#else
        const int fd = ::shm_open(name.data(), O_RDWR, 0);
        if (fd == -1) return false;
        struct stat info{};
        if (::fstat(fd, &info) == 0 && info.st_size > 0) {
            size_ = static_cast<std::size_t>(info.st_size);
            auto* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr != MAP_FAILED) address_ = ptr;
        }
        ::close(fd);
#endif
        return address_ && size_ >= minimum;
    }

    void* data() const noexcept { return address_; }
    std::size_t size() const noexcept { return size_; }
};

inline std::mutex region_mutex;
inline std::unordered_map<std::string, shared_region*> local_regions;
inline thread_local std::vector<std::unique_ptr<shared_region>> worker_regions;

inline void* resolve_region(shm_name name, std::size_t offset, std::size_t size) {
    auto resolve = [&](shared_region& region) -> void* {
        if (offset > region.size() || size > region.size() - offset) std::terminate();
        return static_cast<std::byte*>(region.data()) + offset;
    };
    {
        std::lock_guard lock(region_mutex);
        if (auto item = local_regions.find(name.data()); item != local_regions.end()) {
            return resolve(*item->second);
        }
    }
    for (auto& region : worker_regions) {
        if (region->name == name) return resolve(*region);
    }
    auto region = std::make_unique<shared_region>();
    if (!region->open(name)) std::terminate();
    auto* data = resolve(*region);
    worker_regions.push_back(std::move(region));
    return data;
}

} // namespace detail

template<shm_safe T> class shm_buffer;

// A shared region identity and element bounds, with no process-local pointer.
// The originating buffer must outlive every use of the descriptor.
template<shm_safe T>
class shm_span {
    detail::shm_name name_{};
    std::size_t offset_ = 0;
    std::size_t count_ = 0;

    shm_span(detail::shm_name name, std::size_t offset, std::size_t count) noexcept
        : name_(name), offset_(offset), count_(count) {}
    template<shm_safe U> friend class shm_buffer;
    template<shm_safe U> friend class shm_span;

public:
    shm_span() = default;
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] T* data() const {
        if (name_[0] == '\0') return nullptr;
        return static_cast<T*>(detail::resolve_region(name_, offset_ * sizeof(T), count_ * sizeof(T)));
    }
    [[nodiscard]] std::span<T> local() const { return {data(), count_}; }
    [[nodiscard]] shm_span<const T> as_const() const noexcept { return {name_, offset_, count_}; }
    [[nodiscard]] shm_span subspan(std::size_t offset, std::size_t count) const noexcept {
        if (offset > count_ || count > count_ - offset) std::terminate();
        return {name_, offset_ + offset, count};
    }
};

template<shm_safe T>
inline constexpr bool enable_shm_type<shm_span<T>> = true;

// Move-only ownership of an OS shared mapping. Call create() to observe
// allocation failure. The buffer is zero-initialized by the operating system.
template<shm_safe T>
class shm_buffer {
    std::unique_ptr<detail::shared_region> region_;
    std::size_t count_ = 0;

    void reset() noexcept {
        if (!region_) return;
        std::lock_guard lock(detail::region_mutex);
        detail::local_regions.erase(region_->name.data());
        region_.reset();
    }

public:
    shm_buffer(const shm_buffer&) = delete;
    shm_buffer& operator=(const shm_buffer&) = delete;
    shm_buffer(shm_buffer&& other) noexcept
        : region_(std::move(other.region_)), count_(std::exchange(other.count_, 0)) {}
    shm_buffer& operator=(shm_buffer&& other) noexcept {
        if (this == &other) return *this;
        reset();
        region_ = std::move(other.region_);
        count_ = std::exchange(other.count_, 0);
        return *this;
    }
    ~shm_buffer() { reset(); }

    [[nodiscard]] static result<shm_buffer> create(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            return error{fault_kind::resource_exhausted};
        }
        auto region = std::make_unique<detail::shared_region>();
        if (!region->create(std::max<std::size_t>(1, count * sizeof(T)))) {
            return error{fault_kind::resource_exhausted};
        }
        {
            std::lock_guard lock(detail::region_mutex);
            detail::local_regions.emplace(region->name.data(), region.get());
        }
        return shm_buffer(std::move(region), count);
    }

    [[nodiscard]] std::span<T> local() noexcept {
        return {region_ ? static_cast<T*>(region_->data()) : nullptr, count_};
    }
    [[nodiscard]] shm_span<T> span() const noexcept {
        if (!region_) return {};
        return {region_->name, 0, count_};
    }

private:
    explicit shm_buffer(std::unique_ptr<detail::shared_region> region, std::size_t count) noexcept
        : region_(std::move(region)), count_(count) {}
};

namespace detail {

struct kernel {
    const char* name;
    const void* identity;
    std::size_t size;
    void (*invoke)(void*);
};

inline auto& kernels() {
    static std::vector<kernel> table;
    return table;
}

template<auto Fn>
inline constexpr char kernel_identity = 0;

template<class>
struct kernel_signature;

template<class Out, class In>
struct kernel_signature<Out(*)(In)> {
    using input = std::remove_cv_t<In>;
    using output = Out;
};

template<class Out, class In>
struct kernel_signature<Out(*)(In) noexcept> : kernel_signature<Out(*)(In)> {};

template<auto Fn>
struct kernel_layout {
    using input = typename kernel_signature<decltype(Fn)>::input;
    using output = typename kernel_signature<decltype(Fn)>::output;
    using wire_output = std::conditional_t<std::is_void_v<output>, std::byte, output>;
    static_assert(shm_safe<input>);
    static_assert(shm_safe<wire_output>);
    struct slot {
        std::array<std::byte, sizeof(input)> in;
        std::array<std::byte, sizeof(wire_output)> out;
    };
    static constexpr std::size_t capacity = std::clamp<std::size_t>(16384 / sizeof(slot), 1, 64);
    static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);

    std::uint32_t end;
    alignas(std::atomic_ref<std::uint32_t>::required_alignment) std::uint32_t completed;
    std::array<slot, capacity> work;
};

template<auto Fn>
bool register_kernel(const char* name) {
    using layout = kernel_layout<Fn>;
    auto& entries = kernels();
    for (auto& entry : entries) {
        if (std::string_view(entry.name) == name) {
            if (entry.identity != &kernel_identity<Fn>) std::terminate();
            return true;
        }
    }
    entries.push_back({name, &kernel_identity<Fn>, sizeof(layout), [](void* memory) {
        auto& wire = *static_cast<layout*>(memory);
        auto progress = std::atomic_ref(wire.completed);
        const auto first = progress.load(std::memory_order_acquire);
        const auto limit = wire.end;
        if (first > limit || limit > layout::capacity) std::terminate();
        for (auto i = first; i < limit; ++i) {
            auto& slot = wire.work[i];
            auto input = std::bit_cast<typename layout::input>(slot.in);
            if constexpr (std::is_void_v<typename layout::output>) {
                std::invoke(Fn, input);
            } else {
                const auto output = std::invoke(Fn, input);
                std::memcpy(slot.out.data(), &output, sizeof(output));
            }
            // The host can recover this prefix even if the next kernel
            // faults before the process sends an acknowledgement.
            progress.store(i + 1, std::memory_order_release);
        }
    }});
    return true;
}

inline std::string executable;
inline constexpr char worker_flag[] = "--silk-worker";

#if defined(_WIN32)
inline bool byte_read(HANDLE handle, char& byte) noexcept {
    DWORD size = 0;
    return ReadFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
inline bool byte_write(HANDLE handle, char byte) noexcept {
    DWORD size = 0;
    return WriteFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
#else
inline constexpr int worker_socket = 3;

inline bool byte_read(int socket, char& byte) noexcept {
    ssize_t size;
    do { size = ::recv(socket, &byte, 1, 0); } while (size < 0 && errno == EINTR);
    return size == 1;
}
inline bool byte_write(int socket, char byte) noexcept {
    ssize_t size;
#if defined(MSG_NOSIGNAL)
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    do { size = ::send(socket, &byte, 1, flags); } while (size < 0 && errno == EINTR);
    return size == 1;
}
#endif

class worker_process {
#if defined(_WIN32)
    HANDLE pid_ = nullptr;
    HANDLE input_ = nullptr;
    HANDLE output_ = nullptr;
#else
    pid_t pid_ = -1;
    int socket_ = -1;
#endif

public:
    ~worker_process() { reset(); }

    bool running() const noexcept {
#if defined(_WIN32)
        return pid_ != nullptr;
#else
        return pid_ != -1;
#endif
    }

    void reset() noexcept {
#if defined(_WIN32)
        if (input_) CloseHandle(std::exchange(input_, nullptr));
        if (output_) CloseHandle(std::exchange(output_, nullptr));
        if (pid_) {
            WaitForSingleObject(pid_, INFINITE);
            CloseHandle(std::exchange(pid_, nullptr));
        }
#else
        if (socket_ != -1) ::close(std::exchange(socket_, -1));
        if (pid_ != -1) {
            int status;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
            pid_ = -1;
        }
#endif
    }

    bool exchange(char command) noexcept {
#if defined(_WIN32)
        return byte_write(input_, command) && receive('d');
#else
        return byte_write(socket_, command) && receive('d');
#endif
    }

    bool spawn(std::string_view name, const shm_name& region) {
        if (launch(name, region) && receive('r')) return true;
        reset();
        return false;
    }

private:
    bool receive(char marker) noexcept {
        char reply = 0;
#if defined(_WIN32)
        return byte_read(output_, reply) && reply == marker;
#else
        return byte_read(socket_, reply) && reply == marker;
#endif
    }

    bool launch(std::string_view name, const shm_name& region) {
#if defined(_WIN32)
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE child_input = nullptr;
        HANDLE child_output = nullptr;
        const bool pipes = CreatePipe(&child_input, &input_, &sa, 0) &&
            CreatePipe(&output_, &child_output, &sa, 0) &&
            SetHandleInformation(input_, HANDLE_FLAG_INHERIT, 0) &&
            SetHandleInformation(output_, HANDLE_FLAG_INHERIT, 0);
        if (pipes) {
            std::array<wchar_t, 32768> path{};
            const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (length && length < path.size()) {
                auto ascii = [](std::string_view value) { return std::wstring(value.begin(), value.end()); };
                auto cli = L"\"" + std::wstring(path.data(), length) + L"\" " + ascii(worker_flag) +
                    L" " + ascii(name) + L" " + ascii(region.data());
                HANDLE sink = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                SIZE_T bytes = 0;
                InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
                auto storage = std::make_unique_for_overwrite<std::byte[]>(bytes);
                auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
                if (sink != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
                    HANDLE inherited[]{child_input, child_output, sink};
                    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                  inherited, sizeof(inherited), nullptr, nullptr)) {
                        STARTUPINFOEXW startup{};
                        startup.StartupInfo.cb = sizeof(startup);
                        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                        startup.StartupInfo.hStdInput = child_input;
                        startup.StartupInfo.hStdOutput = child_output;
                        startup.StartupInfo.hStdError = sink;
                        startup.lpAttributeList = attributes;
                        PROCESS_INFORMATION process{};
                        const auto flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
                        if (CreateProcessW(path.data(), cli.data(), nullptr, nullptr, TRUE, flags,
                                           nullptr, nullptr, &startup.StartupInfo, &process)) {
                            CloseHandle(process.hThread);
                            pid_ = process.hProcess;
                        }
                    }
                    DeleteProcThreadAttributeList(attributes);
                }
                if (sink != INVALID_HANDLE_VALUE) CloseHandle(sink);
            }
        }
        if (child_input) CloseHandle(child_input);
        if (child_output) CloseHandle(child_output);
        if (!running()) reset();
        return running();
#else
        if (executable.empty()) return false;
        int pair[2];
#if defined(__linux__)
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return false;
#else
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return false;
        for (int socket : pair) {
            int one = 1;
            ::fcntl(socket, F_SETFD, FD_CLOEXEC);
            ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        // The child descriptor must differ from dup2's destination. Otherwise
        // its close-on-exec flag could survive on the control channel.
        const int inherited = ::fcntl(pair[1], F_DUPFD_CLOEXEC, worker_socket + 1);
        ::close(pair[1]);
        if (inherited < 0) {
            ::close(pair[0]);
            return false;
        }
        posix_spawn_file_actions_t actions;
        int code = ::posix_spawn_file_actions_init(&actions);
        if (code == 0) {
            code = ::posix_spawn_file_actions_adddup2(&actions, inherited, worker_socket);
            auto flag = std::string(worker_flag);
            auto key = std::string(name);
            auto mapping = std::string(region.data());
            auto path = executable;
            char* launcher = std::getenv("SILK_WORKER_LAUNCHER");
            std::array<char*, 6> argv{};
            std::size_t next = 0;
            if (launcher && *launcher) argv[next++] = launcher;
            argv[next++] = path.data();
            argv[next++] = flag.data();
            argv[next++] = key.data();
            argv[next++] = mapping.data();
#if defined(__APPLE__)
            auto** env = *_NSGetEnviron();
#else
            auto** env = ::environ;
#endif
            pid_t child = -1;
            if (code == 0) code = ::posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), env);
            if (code == 0) pid_ = child;
            ::posix_spawn_file_actions_destroy(&actions);
        }
        ::close(inherited);
        if (code != 0) ::close(pair[0]);
        else socket_ = pair[0];
        return code == 0;
#endif
    }
};

template<auto Fn>
class isolated_pool {
    using layout = kernel_layout<Fn>;
    using In = typename layout::input;
    using Out = typename layout::output;
    struct lane {
        std::mutex mutex;
        shared_region region;
        worker_process process;
    };

    std::vector<std::unique_ptr<lane>> lanes_;
    const char* name_ = nullptr;

public:
    isolated_pool() {
        for (auto& entry : kernels()) {
            if (entry.identity == &kernel_identity<Fn>) name_ = entry.name;
        }
        auto count = executor::get().size();
        for (unsigned i = 0; i < count; ++i) lanes_.push_back(std::make_unique<lane>());
    }

    static isolated_pool& instance() {
        static isolated_pool pool;
        return pool;
    }

    result<Out> run(std::size_t index, const In& input) {
        auto& lane = *lanes_[index % lanes_.size()];
        std::lock_guard lock(lane.mutex);
        result<Out> output(error{fault_kind::resource_exhausted});
        const auto bytes = std::as_bytes(std::span{&input, std::size_t{1}});
        dispatch(lane, bytes, 'w', [&](std::size_t, result<Out> value) { output = std::move(value); });
        return output;
    }

    template<class Input, class Emit>
    void collect(std::size_t count, Input input, Emit emit) {
        const auto active = std::min(count, lanes_.size());
        for_ranges(pool_for(active, 1), 0, active, 1, [&](auto first, auto last) {
            for (auto index = first; index < last; ++index) collect_lane(index, count, input, emit);
        }, true);
    }

private:
    template<class Input, class Emit>
    void collect_lane(std::size_t index, std::size_t count, const Input& input, const Emit& emit) {
        auto& lane = *lanes_[index];
        const auto stride = lanes_.size();
        const auto capacity = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
        std::vector<std::byte> inputs(capacity * sizeof(In));
        std::vector<std::optional<result<Out>>> outputs(capacity);
        while (index < count) {
            const auto length = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
            for (std::size_t i = 0; i < length; ++i) {
                // Range dereference may execute user code and reenter this pool.
                const In& value = input(index + i * stride);
                std::memcpy(inputs.data() + i * sizeof(In), &value, sizeof(In));
            }
            {
                std::lock_guard lock(lane.mutex);
                dispatch(lane, std::span(inputs).first(length * sizeof(In)), 'b',
                         [&](std::size_t i, result<Out> value) { outputs[i].emplace(std::move(value)); });
                if (lane.process.running() && !lane.process.exchange('u')) lane.process.reset();
            }
            for (std::size_t i = 0; i < length; ++i) {
                emit(index + i * stride, std::move(*outputs[i]));
                outputs[i].reset();
            }
            index += length * stride;
        }
    }

    template<class Emit>
    void dispatch(lane& lane, std::span<const std::byte> input, char command, Emit emit) {
        const auto length = static_cast<std::uint32_t>(input.size() / sizeof(In));
        if (!name_ || (!lane.region.data() && !lane.region.create(sizeof(layout)))) {
            for (std::size_t i = 0; i < length; ++i) emit(i, error{fault_kind::resource_exhausted});
            return;
        }
        auto& wire = *static_cast<layout*>(lane.region.data());
        for (std::size_t i = 0; i < length; ++i) {
            std::memcpy(wire.work[i].in.data(), input.data() + i * sizeof(In), sizeof(In));
        }
        wire.end = length;
        auto progress = std::atomic_ref(wire.completed);
        std::uint32_t next = 0;
        while (next < length) {
            if (!lane.process.running() && !lane.process.spawn(name_, lane.region.name)) {
                for (; next < length; ++next) emit(next, error{fault_kind::resource_exhausted});
                return;
            }
            progress.store(next, std::memory_order_release);
            const bool acknowledged = lane.process.exchange(command);
            if (!acknowledged) lane.process.reset();
            const auto completed = progress.load(std::memory_order_acquire);
            if (completed < next || completed > length || (acknowledged && completed != length)) {
                lane.process.reset();
                for (; next < length; ++next) emit(next, error{fault_kind::worker_crashed});
                return;
            }
            for (; next < completed; ++next) {
                if constexpr (std::is_void_v<Out>) emit(next, result<Out>{});
                else emit(next, result<Out>::success(std::bit_cast<Out>(wire.work[next].out)));
            }
            if (next < length) {
                emit(next++, error{fault_kind::worker_crashed});
            }
            if (!lane.process.running()) (void)lane.process.spawn(name_, lane.region.name);
        }
    }

};

} // namespace detail

// Call at the start of main() and return the supplied code in worker mode.
[[nodiscard]] inline std::optional<int> worker_main(int argc, char** argv) {
    detail::executable = argv[0];
    if (argc < 2 || std::string_view(argv[1]) != detail::worker_flag) return std::nullopt;
    if (argc != 4) return 127;
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    auto in = GetStdHandle(STD_INPUT_HANDLE);
    auto out = GetStdHandle(STD_OUTPUT_HANDLE);
#else
    const struct rlimit limit{0, 0};
    if (::setrlimit(RLIMIT_CORE, &limit) != 0) return 127;
#if defined(__linux__)
    // core_pattern can pipe a dump to a helper even with a zero rlimit.
    struct disable_core_helper {
        int previous = ::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
        ~disable_core_helper() {
            if (previous == 1) (void)::prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
        }
    } dumpability;
    if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) return 127;
#endif
    const auto in = detail::worker_socket;
    const auto out = detail::worker_socket;
#endif
    detail::shm_name name{};
    const auto key = std::string_view(argv[3]);
    if (key.size() >= name.size()) return 127;
    std::copy(key.begin(), key.end(), name.begin());
    for (const auto& entry : detail::kernels()) {
        if (std::string_view(argv[2]) != entry.name) continue;
        detail::shared_region region;
        if (!region.open(name, entry.size) || !detail::byte_write(out, 'r')) return 127;
        char command;
        while (detail::byte_read(in, command)) {
            if (command == 'b' || command == 'w') entry.invoke(region.data());
            else if (command != 'u') return 127;
            // A batch keeps mappings valid across its commands. The parent
            // drops the batch lease before returning from collect().
            if (command != 'b') detail::worker_regions.clear();
            if (!detail::byte_write(out, 'd')) break;
        }
        return 0;
    }
    return 127;
}

#define SILK_DETAIL_CAT_IMPL(a, b) a##b
#define SILK_DETAIL_CAT(a, b) SILK_DETAIL_CAT_IMPL(a, b)
#define SILK_ISOLATED_KERNEL(fn) \
    [[maybe_unused]] static const bool SILK_DETAIL_CAT(silk_kernel_, __COUNTER__) = \
        ::silk::detail::register_kernel<&fn>(#fn)

} // namespace silk
