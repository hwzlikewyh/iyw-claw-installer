#pragma once
// 运行环境事务：原 iyw-environment 助手的完整职能，由安装向导自身承担。
// 布局、清单字段、事务与恢复语义与助手保持一致，应用侧读取的契约不变。
#include "installer.h"
#include <nlohmann/json.hpp>
#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace setup::env {

using Json = nlohmann::json;

// 进度与诊断按行输出，供应用侧读取；并行准备时必须串行写入。
void EmitLine(const Json& value);

// 向导在进程内执行环境事务时使用：每条进度行都会回调，状态变化后触发心跳。
// 两个回调都可能被多个准备线程触发，内部已串行化；回调内不得再次写入进度。
void SetProgressLineSink(std::function<void(const Json&)> sink);
void SetProgressTick(std::function<void()> tick);

// ---------------------------------------------------------------- 失败与退出码

struct Error : std::runtime_error {
    std::string code;     // NETWORK / INTEGRITY / UNSUPPORTED / BUSY / PLAN / FILE；空表示通用失败
    bool retryable = false;
    int osError = 0;      // 文件类失败的系统错误码
    Error(std::string code, const std::string& message, bool retryable = false, int osError = 0);
    // Windows 上被占用或暂时拒绝的文件操作可以重试。
    bool TransientFile() const;
    bool PermissionDenied() const;
};

Error FileFailure(const std::string& action, const fs::path& path, int osError);
// 保留底层的分类与可重试性，只在消息前追加上下文。
Error WithContext(const std::string& context, const Error& original);
Error NetworkError(const std::string& message);
int ExitCode(const std::exception& error);

template <class Operation>
auto RetryFile(const std::string& action, const fs::path& path, Operation&& operation) {
    using namespace std::chrono;
    const auto started = steady_clock::now();
    auto delay = milliseconds(100);
    for (unsigned attempt = 1;; ++attempt) {
        try {
            return operation();
        } catch (const Error& error) {
            const auto remaining = duration_cast<milliseconds>(seconds(15) - (steady_clock::now() - started));
            if (!error.TransientFile() || remaining.count() <= 0)
                throw WithContext(action + "：" + path.u8string() + "（第 " + std::to_string(attempt) + " 次尝试）", error);
            std::this_thread::sleep_for(std::min(delay, remaining));
            delay = std::min(delay * 2, milliseconds(2000));
        }
    }
}

template <class Operation>
auto RetryRun(const std::string& component, Operation&& operation) {
    static constexpr unsigned Attempts = 3;
    static constexpr unsigned BackoffSeconds[2] = {1, 3};
    for (unsigned attempt = 1; attempt <= Attempts; ++attempt) {
        try {
            return operation();
        } catch (const Error& error) {
            if (!error.retryable || attempt == Attempts)
                throw WithContext("组件 " + component + "，第 " + std::to_string(attempt) + " 次尝试失败", error);
            EmitLine(Json{{"componentId", component}, {"phase", "retrying"}, {"attempt", attempt},
                {"maxAttempts", Attempts},
                {"message", component + "：第 " + std::to_string(attempt) + "/" + std::to_string(Attempts) +
                    " 次尝试失败，正在重试：" + error.what()}});
            std::this_thread::sleep_for(std::chrono::seconds(BackoffSeconds[attempt - 1]));
        }
    }
    throw Error("", "重试循环未返回结果");
}

// 组件级只恢复文件错误；网络下载已有独立重试，避免嵌套放大请求。
template <class Operation>
auto RetryComponent(const std::string& component, Operation&& operation) {
    static constexpr unsigned Attempts = 3;
    static constexpr unsigned BackoffSeconds[2] = {1, 3};
    for (unsigned attempt = 1; attempt <= Attempts; ++attempt) {
        try {
            return operation();
        } catch (const Error& error) {
            if (!error.TransientFile() || attempt == Attempts)
                throw WithContext("组件 " + component + "，第 " + std::to_string(attempt) + " 次尝试失败", error);
            EmitLine(Json{{"componentId", component}, {"phase", "retrying"}, {"attempt", attempt},
                {"maxAttempts", Attempts},
                {"message", component + "：第 " + std::to_string(attempt) + "/" + std::to_string(Attempts) +
                    " 次尝试失败，正在重试：" + error.what()}});
            std::this_thread::sleep_for(std::chrono::seconds(BackoffSeconds[attempt - 1]));
        }
    }
    throw Error("", "重试循环未返回结果");
}

// ---------------------------------------------------------------- 数据模型

struct InventoryEntry {
    std::string componentKey, componentKind, currentVersion, sha256;
    bool active = true, pinned = false, healthy = false, lkg = true;
};

struct EnvironmentArtifact {
    std::string minOsVersion, versionId, artifactId, packageKind, fileName, sha256, url;
    std::uint64_t size = 0;
};

struct EnvironmentAction {
    std::string componentId, componentKind, action, version;
    bool optional = false;
    EnvironmentArtifact artifact;
};

struct EnvironmentPlan {
    std::string planId, pcVersion, target, arch;
    std::uint64_t catalogRevision = 0, bindingRevision = 0;
    std::vector<EnvironmentAction> actions;
};

struct FileRecord {
    std::string path, sha256;
    std::uint64_t size = 0;
    std::optional<std::string> linkTarget;
};

struct InstalledComponent {
    std::string minOsVersion, componentId, componentKind, version, versionId, artifactId, packageKind,
        artifactSha256, relativePath;
    bool optional = false;
    std::map<std::string, std::string> entrypoints;
    std::vector<FileRecord> files;
};

struct EnvironmentSnapshot {
    unsigned schemaVersion = 1;
    std::string generation, pcVersion, target, arch, createdAt;
    std::uint64_t catalogRevision = 0, bindingRevision = 0;
    std::optional<std::vector<std::string>> selectedComponents;
    std::vector<InstalledComponent> components;
};

struct PreparedComponent {
    InstalledComponent component;
    bool staged = false;
};

struct PreparedState {
    std::string transactionId, planId, pcVersion, target, arch, createdAt;
    std::uint64_t catalogRevision = 0, bindingRevision = 0;
    std::vector<PreparedComponent> components;
};

struct ResolveRequest {
    std::optional<std::string> osVersion;
    std::string installationId, clientVersion, pcVersion, target, arch;
    std::vector<InventoryEntry> inventory;
};

Json ToJson(const InventoryEntry& value);
Json ToJson(const FileRecord& value);
Json ToJson(const InstalledComponent& value);
Json ToJson(const EnvironmentSnapshot& value);
Json ToJson(const PreparedState& value);
Json ToJson(const ResolveRequest& value);

EnvironmentArtifact ArtifactFromJson(const Json& value);
EnvironmentAction ActionFromJson(const Json& value);
EnvironmentPlan PlanFromJson(const Json& value);
FileRecord FileRecordFromJson(const Json& value);
InstalledComponent ComponentFromJson(const Json& value);
EnvironmentSnapshot SnapshotFromJson(const Json& value);
PreparedState PreparedFromJson(const Json& value);

// ---------------------------------------------------------------- 布局与基础工具

struct Layout {
    fs::path root, runtime, inventory, staging, quarantine, logs;
    static Layout Resolve();
    void Ensure() const;
    fs::path CurrentSnapshot() const;
    fs::path PendingTransaction() const;
    fs::path TransactionDir(const std::string& transaction) const;
    fs::path ComponentDir(const std::string& component, const std::string& version, const std::string& platform) const;
};

struct PlatformIds {
    std::string target, arch, platform;
};

PlatformIds CurrentPlatformIds();
std::string SafeSegment(const std::string& value, const char* label);
std::string SlashRelative(const fs::path& root, const fs::path& path);
fs::path FromSlash(const fs::path& root, const std::string& relative);
std::optional<std::string> EnvironmentValue(const char* name);
std::vector<std::string> Split(const std::string& text, char separator);
std::string LowerAscii(std::string text);
void RequireSpace(const fs::path& path, std::uint64_t required);

// 环境写入锁：立即尝试失败时抛出 BUSY，等待模式下按回调上报。
class WriterLock {
public:
    explicit WriterLock(const fs::path& path, std::chrono::seconds timeout = std::chrono::seconds(0),
        const std::function<void()>& onWait = {});
    ~WriterLock();
    WriterLock(WriterLock&& other) noexcept;
    WriterLock(const WriterLock&) = delete;
    WriterLock& operator=(const WriterLock&) = delete;
private:
    fs::path path_;
#ifdef _WIN32
    void* handle_ = nullptr;
#else
    int descriptor_ = -1;
#endif
};

WriterLock EnvironmentLock(const Layout& layout);

// 带环境变量覆盖与移除的进程执行；标准输出与错误写入日志文件。
struct ProcessSpec {
    fs::path executable;
    std::vector<std::string> arguments;
    fs::path directory;
    fs::path log;
    unsigned timeoutSeconds = 0;
    std::map<std::string, std::string> set;
    std::vector<std::string> remove;
    std::function<void()> poll;
};

void RunLogged(const ProcessSpec& spec);
std::string ReadTail(const fs::path& path, std::uint64_t maxBytes);
std::string NewUuid(bool simple);
std::string NowRfc3339();

void CreateDirectories(const fs::path& path);
void RemoveAll(const fs::path& path);
void RemoveFile(const fs::path& path);
void RenamePath(const fs::path& from, const fs::path& to);
// 名称避开 Windows 头文件里的 ReplaceFile / CopyFile 宏。
void ReplaceFileAtomic(const fs::path& from, const fs::path& to);
void CopyFileTo(const fs::path& from, const fs::path& to);
bool PathExists(const fs::path& path);
bool IsDirectory(const fs::path& path);
bool IsRegularFile(const fs::path& path);
std::uint64_t FileSize(const fs::path& path);
std::string ReadFileBytes(const fs::path& path, std::uint64_t maxBytes);
void WriteFileBytes(const fs::path& path, const std::string& bytes);
// 拒绝符号链接与联接点，与助手的 plain_path 一致。
void PlainPath(const fs::path& path);

std::string HashFilePath(const fs::path& path);
bool ValidFile(const fs::path& path, std::uint64_t size, const std::string& sha256);

// ---------------------------------------------------------------- 进度

namespace progress {
constexpr unsigned Scale = 10000, PrepareShare = 8000, DownloadShare = 6000, ExtractionShare = 2500;
void Configure(const std::optional<fs::path>& path);
void Plan(const std::vector<EnvironmentAction>& actions);
void Phase(const char* value);
std::optional<unsigned> Percent();
void Event(const std::string& component, const std::string& phase, std::uint64_t done, std::uint64_t total);
void Extracted(std::uint64_t done, std::uint64_t total);
void Prepared(const std::string& transaction);
void Committing(std::size_t count);
// 长耗时子步骤没有状态变化时的心跳，让调用方继续刷新界面。
void Heartbeat();
}

// ---------------------------------------------------------------- 计划与下载

EnvironmentPlan ResolvePlan(const ResolveRequest& request);
fs::path EnsureCached(const fs::path& cacheRoot, const EnvironmentArtifact& artifact, const std::string& component);
void Emit(const std::string& component, const std::string& phase, std::uint64_t downloaded, std::uint64_t total);

// ---------------------------------------------------------------- 解包

void Unpack(const fs::path& archive, const fs::path& destination, const std::string& kind, const std::string& fileName);

// ---------------------------------------------------------------- 清单

struct DescribeResult {
    std::vector<FileRecord> files;
    std::map<std::string, std::string> entrypoints;
};

DescribeResult DescribeComponent(const Layout& layout, const std::string& componentId, const fs::path& root);
std::optional<EnvironmentSnapshot> LoadCurrent(const Layout& layout);
std::optional<EnvironmentSnapshot> LoadCurrentForRepair(const Layout& layout);
std::optional<std::string> CurrentPcVersion();
void CheckComponent(const Layout& layout, const InstalledComponent& component, bool fullCheck);
bool VerifyComponent(const Layout& layout, const InstalledComponent& component);
std::vector<InventoryEntry> InstallationInventory(const Layout& layout,
    const std::optional<EnvironmentSnapshot>& snapshot, bool fullCheck);
std::vector<InventoryEntry> SelectedInstallationInventory(const Layout& layout,
    const std::optional<EnvironmentSnapshot>& snapshot, const std::vector<std::string>& components);
void WriteJson(const fs::path& path, const Json& value);
PreparedState ReadPrepared(const Layout& layout, const std::string& transaction);
std::vector<const FileRecord*> ImmutableRecords(const std::string& componentId, const std::vector<FileRecord>& records);
void ValidateEntrypoints(const std::string& component, const std::map<std::string, std::string>& values);

// ---------------------------------------------------------------- 激活与恢复

namespace journal {
void Begin(const Layout& layout, const std::string& transaction);
void Record(const Layout& layout, const std::string& transaction, const PreparedComponent& prepared);
void Finish(const Layout& layout);
void MarkCommitted(const Layout& layout, const std::string& transaction);
void Recover(const Layout& layout, const std::optional<std::string>& expected);
}

void ActivateCommit(const Layout& layout, const PreparedState& state, const EnvironmentSnapshot& snapshot);

// ---------------------------------------------------------------- 电脑操作驱动

namespace driver {
inline constexpr char Id[] = "cua-driver";
inline constexpr char Version[] = "0.87.0";
bool Compatible(const EnvironmentAction& action);
void Validate(const EnvironmentAction& action);
void ValidateRecord(const InstalledComponent& component, bool staged);
void Remove();
}

// ---------------------------------------------------------------- 浏览器选择、维护与共享 Python

void ApplyBrowserSelection(EnvironmentPlan& plan, const Layout& layout,
    const std::optional<EnvironmentSnapshot>& current, const std::optional<std::vector<std::string>>& repair);
void InstallMaintenance(const Layout& layout, const PreparedState& state);
// 安装目录里的常驻向导落盘后，用它重写修复入口；同进程后续提交沿用该路径。
// 返回入口是否已经指向该向导。
bool RefreshMaintenanceWizard(const Layout& layout, const fs::path& wizard);
// 提交成功后清除旧安装遗留的助手副本与已退役组件目录；失败不影响已提交的环境。
void RemoveRetiredHelpers(const Layout& layout);
// 成功返回空字符串；失败只返回原因，由调用方记录，不影响已提交的环境。
std::string EnsureSharedPython(const fs::path& runtime, const fs::path& uv, const std::function<void(const std::string&)>& report);

// ---------------------------------------------------------------- 系统兼容（仅 macOS 生效）

// 非 macOS 平台恒为空；读取失败按助手语义抛出，由调用方决定是否中断。
std::optional<std::string> CurrentOsVersion();
void RequireComponent(const std::string& component, const std::string& version, const std::string& minimum);
void RequireMacOs(const std::string& minimum);
// macOS 低于 12.0 时只提供基础 Git；非 macOS 恒为 false。
bool BasicGitOnly();
// 已安装组件记录的 Git 模式必须与当前系统一致，否则要求修复。
void RequireGitProfile(const std::string& component, bool basic);
// 基础模式标记文件与入口名；主程序按同一入口名判断安装模式。
extern const char BasicGitProfileFile[];
extern const char BasicGitEntrypoint[];
// 在受管暂存目录内把已核验的官方 Git 归档转换为 macOS 11 基础模式。
void PrepareBasicGit(const EnvironmentAction& action, const fs::path& root);

// ---------------------------------------------------------------- 安装、修复、更新

std::string Prepare(const std::string& appVersion);
std::string PrepareRepair(const std::string& appVersion, const std::optional<std::vector<std::string>>& components);
void Commit(const std::optional<std::string>& transaction);
void RecoverTransaction(const std::string& transaction);
unsigned Diagnose();
void RunUpdates(const std::string& version, const std::string& command,
    const std::optional<std::string>& component, const std::optional<std::string>& expected);

// ---------------------------------------------------------------- 安装与更新的内部协作
// 仅供 env_install.cpp / env_updates.cpp / env_cli.cpp 共用，不属于对外契约。

struct PrepareContext {
    const Layout& layout;
    const std::string& transaction;
    const std::string& platform;
    const std::optional<EnvironmentSnapshot>& current;
    const std::vector<InventoryEntry>& inventory;
    // 定向修复时保留范围外的健康组件；空表示按计划处理全部组件。
    const std::optional<std::vector<std::string>>& repairComponents;
    bool skipOptional = false;
};

std::string InstallationId(const Layout& layout);
ResolveRequest BuildResolveRequest(const Layout& layout, const std::string& version, std::vector<InventoryEntry> inventory);
void ValidateAction(const EnvironmentAction& action);
void ValidatePlan(const EnvironmentPlan& plan, const std::string& appVersion, const std::string& target,
    const std::string& arch);
// 旧版绑定可能仍返回已退役的可选组件。
void RetireComponents(EnvironmentPlan& plan);
// 已退役组件不再下载或激活；旧清单里的残留随下一次提交消失。
bool IsRetiredComponent(const std::string& componentId);
PreparedState PrepareComponents(const PrepareContext& context, const EnvironmentPlan& plan);
std::string PrepareAndPublish(const PrepareContext& context, const EnvironmentPlan& plan);
void CommitLocked(const Layout& layout, const std::optional<std::string>& transaction);

// ---------------------------------------------------------------- 命令行入口

// 命中环境子命令时返回退出码；未命中返回 std::nullopt。
std::optional<int> RunCli(const std::vector<std::string>& args);

}
