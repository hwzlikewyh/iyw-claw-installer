#include "env.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <utility>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include "windows_support.h"
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace setup::env {
namespace {

constexpr std::chrono::milliseconds PollInterval{100};
constexpr std::chrono::seconds WaitReportInterval{15};

#ifdef _WIN32
std::wstring Wide(const std::string& text) { return fs::u8path(text).wstring(); }

std::string Narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring QuoteArgument(const std::wstring& text) {
    std::wstring out = L"\"";
    unsigned slashes = 0;
    for (const auto c : text) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

bool TryLock(void* handle) {
    OVERLAPPED overlapped{};
    return LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &overlapped) != 0;
}

void TerminateTree(unsigned processId) {
    std::wstring kill = L"taskkill.exe /PID " + std::to_wstring(processId) + L" /T /F";
    STARTUPINFOW silent{};
    silent.cb = sizeof(silent);
    PROCESS_INFORMATION cleanup{};
    if (CreateProcessW(L"taskkill.exe", kill.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
        &silent, &cleanup)) {
        WaitForSingleObject(cleanup.hProcess, 5000);
        CloseHandle(cleanup.hThread);
        CloseHandle(cleanup.hProcess);
    }
}
#endif

}

WriterLock::WriterLock(const fs::path& path, std::chrono::seconds timeout, const std::function<void()>& onWait)
    : path_(path) {
    const auto started = std::chrono::steady_clock::now();
    auto lastWait = started;
#ifdef _WIN32
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        handle_ = nullptr;
        throw FileFailure("打开环境写入锁", path, static_cast<int>(GetLastError()));
    }
    for (;;) {
        if (TryLock(handle_)) return;
        if (std::chrono::steady_clock::now() - started >= timeout) {
            CloseHandle(handle_);
            handle_ = nullptr;
            throw Error("BUSY", "另一个环境操作正在进行，请稍后重试：" + path.u8string());
        }
        const auto now = std::chrono::steady_clock::now();
        if (onWait && now - lastWait >= WaitReportInterval) {
            lastWait = now;
            onWait();
        }
        std::this_thread::sleep_for(PollInterval);
    }
#else
    descriptor_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (descriptor_ < 0) throw FileFailure("打开环境写入锁", path, errno);
    for (;;) {
        if (::flock(descriptor_, LOCK_EX | LOCK_NB) == 0) return;
        if (errno != EWOULDBLOCK && errno != EINTR) {
            const auto code = errno;
            ::close(descriptor_);
            descriptor_ = -1;
            throw FileFailure("锁定环境写入锁", path, code);
        }
        if (std::chrono::steady_clock::now() - started >= timeout) {
            ::close(descriptor_);
            descriptor_ = -1;
            throw Error("BUSY", "另一个环境操作正在进行，请稍后重试：" + path.u8string());
        }
        const auto now = std::chrono::steady_clock::now();
        if (onWait && now - lastWait >= WaitReportInterval) {
            lastWait = now;
            onWait();
        }
        std::this_thread::sleep_for(PollInterval);
    }
#endif
}

WriterLock::WriterLock(WriterLock&& other) noexcept : path_(std::move(other.path_)) {
#ifdef _WIN32
    handle_ = other.handle_;
    other.handle_ = nullptr;
#else
    descriptor_ = other.descriptor_;
    other.descriptor_ = -1;
#endif
}

WriterLock::~WriterLock() {
#ifdef _WIN32
    if (!handle_) return;
    OVERLAPPED overlapped{};
    UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &overlapped);
    CloseHandle(handle_);
#else
    if (descriptor_ < 0) return;
    ::flock(descriptor_, LOCK_UN);
    ::close(descriptor_);
#endif
}

WriterLock EnvironmentLock(const Layout& layout) {
    return WriterLock(layout.runtime / ".environment-writer.lock");
}

void RunLogged(const ProcessSpec& spec) {
    if (spec.executable.empty() || spec.log.empty()) throw Error("", "进程执行参数不完整");
#ifdef _WIN32
    std::wstring command = QuoteArgument(spec.executable.wstring());
    for (const auto& argument : spec.arguments) command += L" " + QuoteArgument(Wide(argument));
    // 环境块按键名排序；先剔除被移除与被覆盖的项，再追加本次设置。
    std::vector<std::pair<std::string, std::wstring>> entries;
    auto* block = GetEnvironmentStringsW();
    if (block) {
        for (auto* cursor = block; *cursor;) {
            const std::wstring entry(cursor);
            cursor += entry.size() + 1;
            const auto equals = entry.find(L'=');
            if (equals == std::wstring::npos || equals == 0) continue;
            entries.emplace_back(LowerAscii(Narrow(entry.substr(0, equals))), entry);
        }
        FreeEnvironmentStringsW(block);
    }
    std::vector<std::pair<std::string, std::wstring>> filtered;
    for (const auto& [key, entry] : entries) {
        bool dropped = false;
        for (const auto& name : spec.remove) {
            if (key == LowerAscii(name)) dropped = true;
        }
        for (const auto& [name, value] : spec.set) {
            if (key == LowerAscii(name)) dropped = true;
        }
        if (!dropped) filtered.emplace_back(key, entry);
    }
    for (const auto& [name, value] : spec.set)
        filtered.emplace_back(LowerAscii(name), Wide(name) + L"=" + Wide(value));
    std::sort(filtered.begin(), filtered.end(),
        [](const auto& left, const auto& right) { return left.first < right.first; });
    std::wstring environment;
    for (const auto& [key, entry] : filtered) {
        environment += entry;
        environment.push_back(L'\0');
    }
    environment.push_back(L'\0');
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    Handle output(CreateFileW(spec.log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr));
    if (output.get() == INVALID_HANDLE_VALUE)
        throw FileFailure("创建进程日志", spec.log, static_cast<int>(GetLastError()));
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.get() == INVALID_HANDLE_VALUE)
        throw FileFailure("打开空输入设备", spec.executable, static_cast<int>(GetLastError()));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = output.get();
    startup.hStdError = output.get();
    startup.hStdInput = input.get();
    PROCESS_INFORMATION child{};
    const auto directory = spec.directory.empty() ? spec.executable.parent_path() : spec.directory;
    if (!CreateProcessW(spec.executable.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, environment.data(), directory.c_str(), &startup, &child))
        throw FileFailure("启动进程", spec.executable, static_cast<int>(GetLastError()));
    Handle process(child.hProcess), thread(child.hThread);
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        const auto status = WaitForSingleObject(process.get(), static_cast<DWORD>(PollInterval.count()));
        if (status == WAIT_OBJECT_0) break;
        if (status != WAIT_TIMEOUT) throw Error("", "等待进程结果失败：" + spec.executable.u8string());
        if (spec.poll) spec.poll();
        if (spec.timeoutSeconds &&
            std::chrono::steady_clock::now() - started > std::chrono::seconds(spec.timeoutSeconds)) {
            TerminateTree(child.dwProcessId);
            TerminateProcess(process.get(), 1);
            WaitForSingleObject(process.get(), 5000);
            throw Error("", "进程执行超时（" + std::to_string(spec.timeoutSeconds) + " 秒）：" + spec.executable.u8string());
        }
    }
    DWORD code = 1;
    if (!GetExitCodeProcess(process.get(), &code)) throw Error("", "无法读取进程退出码：" + spec.executable.u8string());
    if (code != 0)
        throw Error("", "进程执行失败（退出码 " + std::to_string(code) + "）：" + spec.executable.u8string());
#else
    std::vector<std::string> environment;
    for (auto** cursor = environ; cursor && *cursor; ++cursor) {
        const std::string entry(*cursor);
        const auto equals = entry.find('=');
        if (equals == std::string::npos || equals == 0) continue;
        const auto key = entry.substr(0, equals);
        bool dropped = false;
        for (const auto& name : spec.remove) {
            if (key == name) dropped = true;
        }
        for (const auto& [name, value] : spec.set) {
            if (key == name) dropped = true;
        }
        if (!dropped) environment.push_back(entry);
    }
    for (const auto& [name, value] : spec.set) environment.push_back(name + "=" + value);
    std::vector<char*> envp;
    for (auto& entry : environment) envp.push_back(entry.data());
    envp.push_back(nullptr);
    std::vector<std::string> words{spec.executable.string()};
    words.insert(words.end(), spec.arguments.begin(), spec.arguments.end());
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    const auto logDescriptor = ::open(spec.log.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (logDescriptor < 0) throw FileFailure("创建进程日志", spec.log, errno);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, logDescriptor, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, logDescriptor, STDERR_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!spec.directory.empty()) posix_spawn_file_actions_addchdir_np(&actions, spec.directory.c_str());
    // 独立进程组：超时可以连同子进程一起结束。
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attributes, 0);
    pid_t child = 0;
    const auto spawned = posix_spawn(&child, spec.executable.c_str(), &actions, &attributes, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    ::close(logDescriptor);
    if (spawned != 0) throw Error("", "无法启动进程：" + spec.executable.string());
    const auto started = std::chrono::steady_clock::now();
    int status = 0;
    for (;;) {
        const auto waited = waitpid(child, &status, WNOHANG);
        if (waited == child) break;
        if (waited < 0 && errno != EINTR) throw Error("", "读取进程状态失败：" + spec.executable.string());
        if (spec.poll) spec.poll();
        if (spec.timeoutSeconds &&
            std::chrono::steady_clock::now() - started > std::chrono::seconds(spec.timeoutSeconds)) {
            ::kill(-child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
            }
            throw Error("", "进程执行超时（" + std::to_string(spec.timeoutSeconds) + " 秒）：" + spec.executable.string());
        }
        std::this_thread::sleep_for(PollInterval);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw Error("", "进程执行失败：" + spec.executable.string());
#endif
}

std::string ReadTail(const fs::path& path, std::uint64_t maxBytes) {
    try {
        std::ifstream file(path, std::ios::binary);
        if (!file) return {};
        const auto size = FileSize(path);
        const auto start = size > maxBytes ? size - maxBytes : 0;
        file.seekg(static_cast<std::streamoff>(start));
        std::string bytes(static_cast<std::size_t>(size - start), '\0');
        file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(file.gcount()));
        while (!bytes.empty() && (bytes.back() == '\n' || bytes.back() == '\r' || bytes.back() == ' '))
            bytes.pop_back();
        return bytes;
    } catch (const std::exception& error) {
        return std::string("无法读取日志：") + error.what();
    }
}

}
