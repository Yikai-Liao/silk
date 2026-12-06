// SPDX-License-Identifier: MIT
#include <unipar/detail/core.hpp>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#elif defined(__APPLE__)
#include <crt_externs.h>
#include <mach/mach.h>
#endif
#if !defined(__APPLE__)
extern char** environ;
#endif
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace unipar::detail {
namespace {

inline std::mutex g_region_mtx;
inline std::unordered_map<std::string, shared_region*> g_local_regions;
inline thread_local std::vector<std::unique_ptr<shared_region>> g_worker_regions;

inline std::mutex g_kernel_mtx;
inline std::vector<kernel_entry>& kernel_table() {
    static std::vector<kernel_entry> table;
    return table;
}

inline std::string g_executable_path;
inline constexpr char kWorkerFlag[] = "--unipar-worker";

#if defined(_WIN32)
inline bool win_byte_read(HANDLE handle, char& byte) noexcept {
    DWORD size = 0;
    return ::ReadFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
inline bool win_byte_write(HANDLE handle, char byte) noexcept {
    DWORD size = 0;
    return ::WriteFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
#else
inline constexpr int kWorkerSocket = 3;

inline bool posix_byte_read(int sock, char& byte) noexcept {
    ssize_t n;
    do {
        n = ::recv(sock, &byte, 1, 0);
    } while (n < 0 && errno == EINTR);
    return n == 1;
}

inline bool posix_byte_write(int sock, char byte) noexcept {
    ssize_t n;
#if defined(MSG_NOSIGNAL)
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    do {
        n = ::send(sock, &byte, 1, flags);
    } while (n < 0 && errno == EINTR);
    return n == 1;
}
#endif

} // namespace

// ----------------------------------------------------------------------------
// Cross-Platform OS Shared Memory (`shared_region`)
// ----------------------------------------------------------------------------
UNIPAR_API shared_region::~shared_region() {
#if defined(_WIN32)
    if (address_) ::UnmapViewOfFile(address_);
    if (os_handle_) ::CloseHandle(reinterpret_cast<HANDLE>(os_handle_));
#else
    if (address_) ::munmap(address_, size_);
    if (creator_ && name[0] != '\0') {
        if (file_backed_) ::unlink(name.data());
        else ::shm_unlink(name.data());
    }
#endif
}

UNIPAR_API bool shared_region::create(std::size_t bytes) {
    static std::atomic<unsigned long long> seq{0};
    const auto id = seq.fetch_add(1, std::memory_order_relaxed);
    size_ = bytes;

#if defined(_WIN32)
    std::snprintf(name.data(), name.size(), "Local\\sk_%lx_%llx",
                  static_cast<unsigned long>(::GetCurrentProcessId()), id);
    const auto total = static_cast<std::uint64_t>(bytes);
    HANDLE mapping = ::CreateFileMappingA(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), name.data());
    if (!mapping || ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mapping) ::CloseHandle(mapping);
        return false;
    }
    os_handle_ = reinterpret_cast<std::uintptr_t>(mapping);
    address_ = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    return address_ != nullptr;
#else
    const auto pid = static_cast<unsigned long>(::getpid());
    const auto tick = static_cast<unsigned long>(now_ns() & 0xffffful);
    // Keep POSIX `shm_open` name strictly <= 30 bytes for XNU (`PSHM_NAMELEN = 31`).
    std::snprintf(name.data(), name.size(), "/sk%lx_%lx_%llx", pid, tick, id);
    int fd = ::shm_open(name.data(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        file_backed_ = false;
        creator_ = true;
    } else if (errno == EPERM || errno == EACCES || errno == ENOSYS || errno == ENOENT) {
        // Sandboxed macOS Seatbelt / container environments without `/dev/shm`
        // block `shm_open` with EPERM; transparently fall back to `/tmp` MAP_SHARED.
        std::snprintf(name.data(), name.size(), "/tmp/sk%lx_%lx_%llx", pid, tick, id);
        fd = ::open(name.data(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        file_backed_ = true;
        creator_ = true;
    } else {
        return false;
    }

    if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
        void* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) address_ = ptr;
    }
    ::close(fd);
    if (!address_) {
        if (file_backed_) ::unlink(name.data());
        else ::shm_unlink(name.data());
        creator_ = false;
        return false;
    }
    return true;
#endif
}

UNIPAR_API bool shared_region::open(shm_name key, std::size_t minimum) {
    name = key;
#if defined(_WIN32)
    HANDLE mapping = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.data());
    if (!mapping) return false;
    os_handle_ = reinterpret_cast<std::uintptr_t>(mapping);
    address_ = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    MEMORY_BASIC_INFORMATION info{};
    if (address_ && ::VirtualQuery(address_, &info, sizeof(info))) {
        size_ = info.RegionSize;
    }
    return address_ && size_ >= minimum;
#else
    file_backed_ = std::strncmp(name.data(), "/tmp/", 5) == 0;
    const int fd = file_backed_
        ? ::open(name.data(), O_RDWR | O_CLOEXEC, 0)
        : ::shm_open(name.data(), O_RDWR, 0);
    if (fd < 0) return false;
    struct stat info{};
    if (::fstat(fd, &info) == 0 && info.st_size > 0) {
        size_ = static_cast<std::size_t>(info.st_size);
        void* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) address_ = ptr;
    }
    ::close(fd);
    return address_ && size_ >= minimum;
#endif
}

UNIPAR_API void register_local_region(const shm_name& name, shared_region* region) {
    std::lock_guard lk(g_region_mtx);
    g_local_regions.emplace(name.data(), region);
}

UNIPAR_API void unregister_local_region(const shm_name& name) noexcept {
    std::lock_guard lk(g_region_mtx);
    g_local_regions.erase(name.data());
}

UNIPAR_API void* resolve_region(shm_name name, std::size_t offset, std::size_t size) {
    auto slice = [&](shared_region& region) -> void* {
        if (offset > region.size() || size > region.size() - offset) std::terminate();
        return static_cast<std::byte*>(region.data()) + offset;
    };
    {
        std::lock_guard lk(g_region_mtx);
        if (auto it = g_local_regions.find(name.data()); it != g_local_regions.end()) {
            return slice(*it->second);
        }
    }
    for (auto& cached : g_worker_regions) {
        if (cached->name == name) return slice(*cached);
    }
    auto opened = std::make_unique<shared_region>();
    if (!opened->open(name)) std::terminate();
    void* ptr = slice(*opened);
    g_worker_regions.push_back(std::move(opened));
    return ptr;
}

// ----------------------------------------------------------------------------
// Isolated Worker Process (`worker_process` & `run_worker_main`)
// ----------------------------------------------------------------------------
UNIPAR_API worker_process::~worker_process() { reset(); }

UNIPAR_API bool worker_process::running() const noexcept {
#if defined(_WIN32)
    return pid_ != -1 && pid_ != 0;
#else
    return pid_ != -1;
#endif
}

UNIPAR_API void worker_process::reset() noexcept {
#if defined(_WIN32)
    if (in_handle_ != -1 && in_handle_ != 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(std::exchange(in_handle_, -1)));
    }
    if (out_handle_ != -1 && out_handle_ != 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(std::exchange(out_handle_, -1)));
    }
    if (pid_ != -1 && pid_ != 0) {
        HANDLE proc = reinterpret_cast<HANDLE>(std::exchange(pid_, -1));
        ::WaitForSingleObject(proc, INFINITE);
        ::CloseHandle(proc);
    }
#else
    if (in_handle_ != -1) {
        ::close(static_cast<int>(std::exchange(in_handle_, -1)));
        out_handle_ = -1;
    }
    if (pid_ != -1) {
        int status = 0;
        const auto child = static_cast<pid_t>(pid_);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
    }
#endif
}

UNIPAR_API bool worker_process::exchange(char command) noexcept {
    char reply = 0;
#if defined(_WIN32)
    return win_byte_write(reinterpret_cast<HANDLE>(in_handle_), command) &&
           win_byte_read(reinterpret_cast<HANDLE>(out_handle_), reply) &&
           reply == 'd';
#else
    const int sock = static_cast<int>(in_handle_);
    return posix_byte_write(sock, command) &&
           posix_byte_read(sock, reply) &&
           reply == 'd';
#endif
}

UNIPAR_API bool worker_process::spawn(std::string_view kernel_name, const shm_name& region_name) {
#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE child_in = nullptr;
    HANDLE child_out = nullptr;
    HANDLE host_in = nullptr;
    HANDLE host_out = nullptr;
    const bool pipes_ok =
        ::CreatePipe(&child_in, &host_in, &sa, 0) &&
        ::CreatePipe(&host_out, &child_out, &sa, 0) &&
        ::SetHandleInformation(host_in, HANDLE_FLAG_INHERIT, 0) &&
        ::SetHandleInformation(host_out, HANDLE_FLAG_INHERIT, 0);
    if (pipes_ok) {
        std::array<wchar_t, 32768> path{};
        const DWORD len = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (len && len < path.size()) {
            auto to_wide = [](std::string_view sv) { return std::wstring(sv.begin(), sv.end()); };
            auto cli = L"\"" + std::wstring(path.data(), len) + L"\" " + to_wide(kWorkerFlag) +
                       L" " + to_wide(kernel_name) + L" " + to_wide(region_name.data());
            HANDLE sink = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            SIZE_T attr_bytes = 0;
            ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
            auto storage = std::make_unique_for_overwrite<std::byte[]>(attr_bytes);
            auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
            if (sink != INVALID_HANDLE_VALUE &&
                ::InitializeProcThreadAttributeList(attrs, 1, 0, &attr_bytes)) {
                HANDLE inherited[]{child_in, child_out, sink};
                if (::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                inherited, sizeof(inherited), nullptr, nullptr)) {
                    STARTUPINFOEXW si{};
                    si.StartupInfo.cb = sizeof(si);
                    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                    si.StartupInfo.hStdInput = child_in;
                    si.StartupInfo.hStdOutput = child_out;
                    si.StartupInfo.hStdError = sink;
                    si.lpAttributeList = attrs;
                    PROCESS_INFORMATION pi{};
                    const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
                    if (::CreateProcessW(path.data(), cli.data(), nullptr, nullptr, TRUE, flags,
                                         nullptr, nullptr, &si.StartupInfo, &pi)) {
                        ::CloseHandle(pi.hThread);
                        pid_ = reinterpret_cast<std::intptr_t>(pi.hProcess);
                        in_handle_ = reinterpret_cast<std::intptr_t>(host_in);
                        out_handle_ = reinterpret_cast<std::intptr_t>(host_out);
                        host_in = nullptr;
                        host_out = nullptr;
                    }
                }
                ::DeleteProcThreadAttributeList(attrs);
            }
            if (sink != INVALID_HANDLE_VALUE) ::CloseHandle(sink);
        }
    }
    if (child_in) ::CloseHandle(child_in);
    if (child_out) ::CloseHandle(child_out);
    if (host_in) ::CloseHandle(host_in);
    if (host_out) ::CloseHandle(host_out);

    char ready = 0;
    if (running() && win_byte_read(reinterpret_cast<HANDLE>(out_handle_), ready) && ready == 'r') {
        return true;
    }
    reset();
    return false;
#else
    if (g_executable_path.empty()) return false;
    int pair[2];
#if defined(__linux__)
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return false;
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return false;
    for (int s : pair) {
        ::fcntl(s, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
        int one = 1;
        ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }
#endif
    const int inherited = ::fcntl(pair[1], F_DUPFD_CLOEXEC, kWorkerSocket + 1);
    ::close(pair[1]);
    if (inherited < 0) {
        ::close(pair[0]);
        return false;
    }

    posix_spawn_file_actions_t actions;
    int code = ::posix_spawn_file_actions_init(&actions);
    if (code == 0) {
        code = ::posix_spawn_file_actions_adddup2(&actions, inherited, kWorkerSocket);
        auto flag = std::string(kWorkerFlag);
        auto key = std::string(kernel_name);
        auto mapping = std::string(region_name.data());
        auto path = g_executable_path;
        char* launcher = std::getenv("UNIPAR_WORKER_LAUNCHER");
        std::array<char*, 6> argv{};
        std::size_t next = 0;
        if (launcher && *launcher) argv[next++] = launcher;
        argv[next++] = path.data();
        argv[next++] = flag.data();
        argv[next++] = key.data();
        argv[next++] = mapping.data();
#if defined(__APPLE__)
        char** env = *_NSGetEnviron();
#else
        char** env = ::environ;
#endif
        pid_t child = -1;
        if (code == 0) code = ::posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), env);
        if (code == 0) pid_ = static_cast<std::intptr_t>(child);
        ::posix_spawn_file_actions_destroy(&actions);
    }
    ::close(inherited);
    if (code != 0) {
        ::close(pair[0]);
        return false;
    }
    in_handle_ = pair[0];
    out_handle_ = pair[0];

    char ready = 0;
    if (posix_byte_read(pair[0], ready) && ready == 'r') return true;
    reset();
    return false;
#endif
}

UNIPAR_API void register_kernel_entry(kernel_entry entry) {
    std::lock_guard lk(g_kernel_mtx);
    auto& entries = kernel_table();
    for (const auto& existing : entries) {
        if (std::string_view(existing.name) == entry.name) {
            if (existing.identity != entry.identity) std::terminate();
            return;
        }
    }
    entries.push_back(entry);
}

UNIPAR_API const kernel_entry* find_kernel_by_identity(const void* identity) noexcept {
    std::lock_guard lk(g_kernel_mtx);
    for (const auto& entry : kernel_table()) {
        if (entry.identity == identity) return &entry;
    }
    return nullptr;
}

UNIPAR_API std::optional<int> run_worker_main(int argc, char** argv) {
    if (argc > 0 && argv[0]) g_executable_path = argv[0];
    if (argc < 2 || std::string_view(argv[1]) != kWorkerFlag) return std::nullopt;
    if (argc != 4) return 127;

#if defined(_WIN32)
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
#else
    const struct rlimit zero_core{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &zero_core);
#if defined(__linux__)
    (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#elif defined(__APPLE__)
    // Detach Mach crash-reporting ports (`ReportCrash`) so intentional worker
    // faults reap immediately without multi-second `.ips` corpse generation.
    (void)::task_set_exception_ports(
        ::mach_task_self(), EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY,
        MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
#endif
    const int in = kWorkerSocket;
    const int out = kWorkerSocket;
#endif

    shm_name key{};
    const auto arg_region = std::string_view(argv[3]);
    if (arg_region.size() >= key.size()) return 127;
    std::copy(arg_region.begin(), arg_region.end(), key.begin());

    const kernel_entry* target = nullptr;
    {
        std::lock_guard lk(g_kernel_mtx);
        for (const auto& entry : kernel_table()) {
            if (std::string_view(argv[2]) == entry.name) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) return 127;

    shared_region region;
#if defined(_WIN32)
    if (!region.open(key, target->size) || !win_byte_write(out, 'r')) return 127;
    char command = 0;
    while (win_byte_read(in, command)) {
        if (command == 'B' || command == 'b' || command == 'w') {
            target->invoke(region.data());
        } else if (command != 'u') {
            return 127;
        }
        if (command != 'b') g_worker_regions.clear();
        if (!win_byte_write(out, 'd')) break;
    }
#else
    if (!region.open(key, target->size) || !posix_byte_write(out, 'r')) return 127;
    char command = 0;
    while (posix_byte_read(in, command)) {
        if (command == 'B' || command == 'b' || command == 'w') {
            target->invoke(region.data());
        } else if (command != 'u') {
            return 127;
        }
        if (command != 'b') g_worker_regions.clear();
        if (!posix_byte_write(out, 'd')) break;
    }
#endif
    return 0;
}

} // namespace unipar::detail
