#include "env.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <system_error>
#include <vector>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace setup::env {
namespace {

constexpr char PythonVersion[] = "3.13";
constexpr unsigned SetupTimeoutSeconds = 10 * 60;
constexpr unsigned ProbeTimeoutSeconds = 15;
constexpr std::chrono::seconds ProgressInterval{15};
constexpr std::chrono::seconds HeartbeatInterval{1};
constexpr std::uint64_t ErrorTailBytes = 4096;
constexpr char Probe[] = "import os,sys; assert sys.version_info[:2] == (3,13); assert sys.prefix != sys.base_prefix; "
    "assert os.path.normcase(os.path.abspath(sys.prefix)) == os.path.normcase(os.path.abspath(sys.argv[1]))";
// 创建目标是固定的宿主环境，不继承任务对项目、解释器或清理行为的覆盖。
const std::vector<std::string> ClearedEnvironment{
    "VIRTUAL_ENV", "CONDA_PREFIX", "PYTHONHOME", "PYTHONPATH", "UV_PROJECT", "UV_WORKING_DIR", "UV_PYTHON",
    "UV_NO_MANAGED_PYTHON", "UV_PYTHON_DOWNLOADS", "UV_VENV_CLEAR", "UV_VENV_SEED"};

// ---------------------------------------------------------------- 共享 Python

fs::path Interpreter(const fs::path& environment) {
#ifdef _WIN32
    return environment / "Scripts" / "python.exe";
#else
    return environment / "bin" / "python";
#endif
}

bool Available(const fs::path& environment) {
    return IsRegularFile(environment / "pyvenv.cfg") && IsRegularFile(Interpreter(environment));
}

bool NonEmpty(const fs::path& directory) {
    std::error_code error;
    fs::directory_iterator iterator(directory, error);
    // 目录不可读时按非空处理，宁可报错也不覆盖已有环境。
    if (error) return true;
    return iterator != fs::directory_iterator();
}

void RunSetup(ProcessSpec spec, const fs::path& log, const std::function<void(const std::string&)>& report) {
    const auto started = std::chrono::steady_clock::now();
    auto lastReport = started, lastHeartbeat = started;
    spec.poll = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastReport >= ProgressInterval) {
            lastReport = now;
            if (report)
                report("正在准备共享 Python 环境，已等待 " +
                    std::to_string(std::chrono::duration_cast<std::chrono::seconds>(now - started).count()) + " 秒");
        }
        if (now - lastHeartbeat >= HeartbeatInterval) {
            lastHeartbeat = now;
            progress::Heartbeat();
        }
    };
    try {
        RunLogged(spec);
    } catch (const std::exception& error) {
        throw Error("", std::string(error.what()) + "；" + ReadTail(log, ErrorTailBytes));
    }
}

std::string VerifyEnvironment(const fs::path& environment, const fs::path& log) {
    ProcessSpec spec;
    spec.executable = Interpreter(environment);
    spec.arguments = {"-I", "-c", Probe, environment.u8string()};
    spec.log = log;
    spec.timeoutSeconds = ProbeTimeoutSeconds;
    try {
        RunLogged(spec);
    } catch (const std::exception& error) {
        return "共享 Python 环境不可用（" + environment.u8string() + "）：" + error.what() + "；" +
            ReadTail(log, ErrorTailBytes);
    }
    return {};
}

// ---------------------------------------------------------------- 修复入口

std::mutex& WizardMutex() {
    static std::mutex mutex;
    return mutex;
}

std::optional<fs::path>& RecordedWizard() {
    static std::optional<fs::path> wizard;
    return wizard;
}

fs::path CurrentExecutable() {
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (!length || length >= buffer.size()) return {};
    return fs::path(buffer.data(), buffer.data() + length);
#else
    return {};
#endif
}

// 显式覆盖优先，其次是本次安装已登记的常驻向导。
fs::path MaintenanceWizard() {
    if (const auto override_ = EnvironmentValue("IYW_CLAW_INSTALLER_PATH")) {
        const auto path = fs::u8path(*override_);
        if (path.is_absolute()) return path;
    }
    std::lock_guard<std::mutex> guard(WizardMutex());
    if (RecordedWizard()) return *RecordedWizard();
#ifdef _WIN32
    // Windows 安装流程会登记常驻向导；未登记时退回当前进程。
    const auto current = CurrentExecutable();
    return current.is_absolute() ? current : fs::path();
#else
    // unix 的常驻向导由安装流程登记；未登记时不写入口，避免指向已经消失的进程。
    return {};
#endif
}

// 旧安装会在 maintenance 下留一份助手副本；一次切换后必须清除，避免再出现未知程序。
void RemoveRetiredBinaries(const fs::path& root) {
    std::error_code error;
    if (!fs::is_directory(root, error)) return;
    std::vector<fs::path> stale, directories;
    for (fs::recursive_directory_iterator iterator(root, error), end; !error && iterator != end; iterator.increment(error)) {
        const auto status = iterator->symlink_status(error);
        if (error) return;
        const auto name = iterator->path().filename().u8string();
        if (fs::is_regular_file(status) && (name == "iyw-environment" || name == "iyw-environment.exe"))
            stale.push_back(iterator->path());
        else if (fs::is_directory(status))
            directories.push_back(iterator->path());
    }
    for (const auto& path : stale) {
        try {
            PlainPath(path);
            RemoveFile(path);
        } catch (const std::exception&) {
            // 清理失败不影响已提交的环境。
        }
    }
    std::sort(directories.begin(), directories.end(),
        [](const fs::path& left, const fs::path& right) { return left.u8string().size() > right.u8string().size(); });
    for (const auto& directory : directories) {
        // 只回收空目录，残留内容留给用户检查。
        std::error_code ignored;
        fs::remove(directory, ignored);
    }
}

void WriteRepairEntrypoints(const fs::path& root, const fs::path& wizard) {
    PlainPath(root);
    RetryFile("创建环境修复目录", root, [&] { CreateDirectories(root); });
    // 应用侧据此定位向导；不依赖品牌化的安装器文件名。
    WriteJson(root / "repair.json", Json{{"schemaVersion", 1}, {"installer", wizard.u8string()}});
#ifdef _WIN32
    // 无 BOM 的 UTF-8 批处理；先切代码页，安装路径中的中文才不会错乱。
    const auto text = std::string("@echo off\r\nchcp 65001 >nul\r\n\"") + wizard.u8string() +
        "\" environment repair > \"%~dp0..\\logs\\environment\\repair-launcher.log\" 2>&1\r\n"
        "echo Environment repair finished, exit code %ERRORLEVEL%.\r\n"
        "echo Log: %~dp0..\\logs\\environment\\repair-launcher.log\r\npause\r\n";
    const auto target = root / "repair.cmd";
    RetryFile("写入环境修复启动器", target, [&] { WriteFileBytes(target, text); });
#else
    const auto text = std::string("#!/bin/sh\nset -eu\nbase=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd)\n"
        "log=\"$base/../logs/environment/repair-launcher.log\"\nmkdir -p \"$(dirname -- \"$log\")\"\n"
        "exec \"") + wizard.u8string() + "\" environment repair >\"$log\" 2>&1\n";
    const auto target = root / "repair.sh";
    RetryFile("写入环境修复启动器", target, [&] { WriteFileBytes(target, text); });
    std::error_code error;
    fs::permissions(target, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
        fs::perms::others_read | fs::perms::others_exec, error);
    if (error) throw FileFailure("设置环境修复启动器权限", target, error.value());
#endif
}

}

void InstallMaintenance(const Layout& layout, const PreparedState& state) {
    SafeSegment(state.pcVersion, "application version");
    const auto wizard = MaintenanceWizard();
    // 没有常驻向导时不写入口；旧助手副本由提交后的清理负责。
    if (wizard.empty()) return;
    WriteRepairEntrypoints(layout.root / "maintenance", wizard);
}

bool RefreshMaintenanceWizard(const Layout& layout, const fs::path& wizard) {
    if (!wizard.is_absolute()) return false;
    {
        std::lock_guard<std::mutex> guard(WizardMutex());
        RecordedWizard() = wizard;
    }
    try {
        WriteRepairEntrypoints(layout.root / "maintenance", wizard);
        return true;
    } catch (const std::exception& error) {
        // 入口写入失败不改变已完成的安装；下次环境提交会重新生成。
        std::fprintf(stderr, "environment repair entrypoint refresh failed: %s\n", error.what());
        return false;
    }
}

void RemoveRetiredHelpers(const Layout& layout) {
    RemoveRetiredBinaries(layout.root / "maintenance");
    // 助手本体也可能作为 environment-maintainer 组件安装过；新清单不再引用它。
    const auto component = layout.runtime / "environment-maintainer";
    try {
        if (!IsDirectory(component)) return;
        PlainPath(component);
        RemoveAll(component);
    } catch (const std::exception&) {
        // 清理失败不影响已提交的环境。
    }
}

std::string EnsureSharedPython(const fs::path& runtime, const fs::path& uv, const std::function<void(const std::string&)>& report) {
    const auto environment = runtime / "envs/python";
    const auto log = runtime / "envs/.python-setup.log";
    try {
        CreateDirectories(runtime / "envs");
    } catch (const std::exception& error) {
        return error.what();
    }
    std::optional<WriterLock> lock;
    try {
        lock.emplace(runtime / "envs/.python-writer.lock", std::chrono::seconds(SetupTimeoutSeconds),
            [&] { if (report) report("另一个窗口正在准备共享 Python 环境，等待完成后复用"); });
    } catch (const std::exception& error) {
        return std::string("共享 Python 环境写入锁不可用：") + error.what();
    }
    try {
        if (Available(environment)) {
            const auto reason = VerifyEnvironment(environment, log);
            if (!reason.empty()) return reason;
            if (report) report("已复用共享 Python 环境");
            return {};
        }
        // 不覆盖已安装依赖或切换已有环境的解释器；损坏时明确报错。
        if (PathExists(environment) && NonEmpty(environment))
            return "共享 Python 环境损坏，保留原目录，请检查：" + environment.u8string();
        if (report) report("正在准备共享 Python 3.13 环境；首次使用可能需要下载解释器");
        ProcessSpec spec;
        spec.executable = uv;
        spec.arguments = {"venv", "--python", PythonVersion, "--managed-python", "--no-project", "--no-config",
            environment.u8string()};
        spec.directory = runtime;
        spec.log = log;
        spec.timeoutSeconds = SetupTimeoutSeconds;
        spec.set["UV_CACHE_DIR"] = (runtime / "cache/uv").u8string();
        spec.set["UV_PYTHON_INSTALL_DIR"] = (runtime / "uv/python").u8string();
        spec.remove = ClearedEnvironment;
        RunSetup(spec, log, report);
        const auto reason = VerifyEnvironment(environment, log);
        if (!reason.empty()) return reason;
        if (report) report("共享 Python 环境已就绪，后续任务直接复用");
        return {};
    } catch (const std::exception& error) {
        return error.what();
    }
}

}
