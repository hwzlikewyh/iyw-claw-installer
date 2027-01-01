#include "env.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <exception>
#include <iostream>
#include <limits>
#include <set>
#include <thread>
#include <utility>

namespace setup::env {
namespace {

struct Slot {
    bool done = false;
    std::optional<PreparedComponent> component;
    std::exception_ptr error;
};

std::string Trim(const std::string& value) {
    std::size_t start = 0, end = value.size();
    while (start < end && std::isspace(static_cast<unsigned char>(value[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return value.substr(start, end - start);
}

// 与助手的 parse::<u64>().unwrap_or_default() 一致：非数字或溢出按 0 处理。
std::uint64_t ParseU64(const std::string& text) {
    if (text.empty() || text.size() > 20) return 0;
    std::uint64_t value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') return 0;
        const auto step = static_cast<std::uint64_t>(digit - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - step) / 10) return 0;
        value = value * 10 + step;
    }
    return value;
}

bool IsOptionalComponent(const EnvironmentAction& action) {
    static const std::set<std::string> ids{"chromix", "agent-browser", "officecli", "cua-driver"};
    return action.optional || ids.count(action.componentId) > 0;
}

unsigned WorkerCount(std::size_t jobs) {
    const auto cores = std::thread::hardware_concurrency();
    const auto available = static_cast<std::size_t>(cores ? cores : 2);
    return static_cast<unsigned>(std::max<std::size_t>(1, std::min(jobs, std::min<std::size_t>(available, 4))));
}

std::string Describe(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& value) {
        return value.what();
    } catch (...) {
        return "未知错误";
    }
}

std::optional<InstalledComponent> AvailableCurrent(const PrepareContext& context, const EnvironmentAction& action) {
    if (!context.current) return std::nullopt;
    for (const auto& component : context.current->components) {
        if (component.componentId != action.componentId) continue;
        const auto healthy = std::any_of(context.inventory.begin(), context.inventory.end(),
            [&](const InventoryEntry& entry) {
                return entry.componentKey == component.componentId && entry.active && entry.healthy &&
                    entry.currentVersion == component.version && entry.sha256 == component.artifactSha256;
            });
        if (healthy) return component;
    }
    return std::nullopt;
}

fs::path Stage(const PrepareContext& context, const EnvironmentAction& action) {
    const auto cache = context.layout.runtime / "cache/downloads";
    const auto archive = EnsureCached(cache, action.artifact, action.componentId);
    const auto staged = context.layout.TransactionDir(context.transaction) / "components" /
        SafeSegment(action.componentId, "component");
    if (PathExists(staged))
        RetryFile("移除上一次的组件暂存目录", staged, [&] { RemoveAll(staged); });
    Emit(action.componentId, "extracting", 0, 0);
    Unpack(archive, staged, action.artifact.packageKind, action.artifact.fileName);
    PrepareBasicGit(action, staged);
    return staged;
}

PreparedComponent DescribeStaged(const PrepareContext& context, const EnvironmentAction& action, const fs::path& staged) {
    const auto described = DescribeComponent(context.layout, action.componentId, staged);
    const auto finalDirectory = context.layout.ComponentDir(action.componentId, action.version, context.platform);
    PreparedComponent prepared;
    prepared.component.minOsVersion = action.artifact.minOsVersion;
    prepared.component.componentId = action.componentId;
    prepared.component.componentKind = action.componentKind;
    prepared.component.optional = action.optional;
    prepared.component.version = action.version;
    prepared.component.versionId = action.artifact.versionId;
    prepared.component.artifactId = action.artifact.artifactId;
    prepared.component.packageKind = action.artifact.packageKind;
    prepared.component.artifactSha256 = action.artifact.sha256;
    prepared.component.relativePath = SlashRelative(context.layout.root, finalDirectory);
    prepared.component.entrypoints = described.entrypoints;
    // 入口标记记录安装模式；系统升级后由清单检查触发重新安装完整 Git。
    if (action.componentId == "git" && BasicGitOnly())
        prepared.component.entrypoints[BasicGitEntrypoint] = BasicGitProfileFile;
    prepared.component.files = described.files;
    prepared.staged = true;
    return prepared;
}

PreparedComponent PrepareAction(const PrepareContext& context, const EnvironmentAction& action) {
    ValidateAction(action);
    // 定向修复保留范围外的健康组件，不顺带更新其版本或制品。
    if (context.repairComponents &&
        std::find(context.repairComponents->begin(), context.repairComponents->end(), action.componentId) ==
            context.repairComponents->end()) {
        auto component = AvailableCurrent(context, action);
        if (!component) throw Error("", "unselected component is unavailable; check the environment again");
        std::cerr << "environment repair: component=" << component->componentId << "; action=preserve; version="
                  << component->version << std::endl;
        Emit(action.componentId, "reused", 0, 0);
        return PreparedComponent{std::move(*component), false};
    }
    // 其他组件的定向更新可以保留旧驱动，但不能下载或激活未经审核的新驱动。
    driver::Validate(action);
    if (auto component = AvailableCurrent(context, action)) {
        if (component->version == action.version && component->componentKind == action.componentKind &&
            component->versionId == action.artifact.versionId && component->artifactId == action.artifact.artifactId &&
            component->packageKind == action.artifact.packageKind &&
            component->artifactSha256 == action.artifact.sha256) {
            component->optional = action.optional;
            component->minOsVersion = action.artifact.minOsVersion;
            Emit(action.componentId, "reused", 0, 0);
            return PreparedComponent{std::move(*component), false};
        }
    }
    if (action.action == "keep") throw Error("", "Fusion keep action does not match an available installed component");
    return DescribeStaged(context, action, Stage(context, action));
}

void PrepareJobs(const PrepareContext& context,
    const std::vector<std::pair<std::size_t, const EnvironmentAction*>>& jobs, std::vector<Slot>& slots) {
    if (jobs.empty()) return;
    const auto workers = WorkerCount(jobs.size());
    std::cerr << "environment preparation: workers=" << workers << "; components=" << jobs.size() << std::endl;
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (unsigned worker = 0; worker < workers; ++worker) {
        threads.emplace_back([&] {
            for (;;) {
                const auto position = next.fetch_add(1);
                if (position >= jobs.size()) break;
                const auto index = jobs[position].first;
                const auto* action = jobs[position].second;
                try {
                    slots[index].component = RetryComponent(action->componentId,
                        [&] { return PrepareAction(context, *action); });
                } catch (...) {
                    slots[index].error = std::current_exception();
                }
                slots[index].done = true;
            }
        });
    }
    for (auto& thread : threads) thread.join();
}

std::vector<PreparedComponent> FinishJobs(const PrepareContext& context, const EnvironmentPlan& plan,
    std::vector<Slot>& slots) {
    std::vector<PreparedComponent> components;
    for (std::size_t index = 0; index < plan.actions.size(); ++index) {
        auto& slot = slots[index];
        if (!slot.done) continue;
        const auto& action = plan.actions[index];
        if (!slot.error) {
            Emit(action.componentId, "component-prepared", 0, 0);
            components.push_back(std::move(*slot.component));
            continue;
        }
        if (!IsOptionalComponent(action)) std::rethrow_exception(slot.error);
        std::cerr << "optional component " << action.componentId << " preparation failed: " << Describe(slot.error)
                  << std::endl;
        if (auto component = AvailableCurrent(context, action)) {
            Emit(action.componentId, "reused", 0, 0);
            components.push_back(PreparedComponent{std::move(*component), false});
        }
        Emit(action.componentId, "optional-skipped", 0, 0);
    }
    return components;
}

std::vector<PreparedComponent> PrepareComponentsInternal(const PrepareContext& context, const EnvironmentPlan& plan) {
    std::set<std::string> seen;
    std::vector<Slot> slots(plan.actions.size());
    std::vector<std::pair<std::size_t, const EnvironmentAction*>> jobs;
    for (std::size_t index = 0; index < plan.actions.size(); ++index) {
        const auto& action = plan.actions[index];
        if (!seen.insert(action.componentId).second) throw Error("", "environment plan contains a duplicate component");
        if (context.skipOptional && IsOptionalComponent(action)) {
            if (auto component = AvailableCurrent(context, action)) {
                Emit(action.componentId, "reused", 0, 0);
                slots[index].component = PreparedComponent{std::move(*component), false};
                slots[index].done = true;
            } else {
                Emit(action.componentId, "optional-skipped", 0, 0);
            }
            continue;
        }
        jobs.emplace_back(index, &action);
    }
    PrepareJobs(context, jobs, slots);
    return FinishJobs(context, plan, slots);
}

std::string PrepareSelected(const std::string& appVersion, bool repair,
    const std::optional<std::vector<std::string>>& components) {
    const auto layout = Layout::Resolve();
    layout.Ensure();
    const auto lock = EnvironmentLock(layout);
    progress::Phase("checking");
    const auto current = repair ? LoadCurrentForRepair(layout) : LoadCurrent(layout);
    const auto platform = CurrentPlatformIds();
    const bool restoreAll = repair && (!current || current->pcVersion != appVersion ||
        current->target != platform.target || current->arch != platform.arch);
    const std::optional<std::vector<std::string>> none;
    const auto& selection = restoreAll ? none : components;
    const auto inventory = selection ? SelectedInstallationInventory(layout, current, *selection)
                                     : InstallationInventory(layout, current, repair);
    const auto request = BuildResolveRequest(layout, appVersion, inventory);
    auto plan = ResolvePlan(request);
    RetireComponents(plan);
    // 浏览器组件按用户显式选择判断，不受清单整体恢复影响。
    ApplyBrowserSelection(plan, layout, current, components);
    progress::Phase("planning");
    ValidatePlan(plan, appVersion, platform.target, platform.arch);
    progress::Plan(plan.actions);
    const auto transaction = NewUuid(true);
    const PrepareContext context{layout, transaction, platform.platform, current, request.inventory, selection, !repair};
    return PrepareAndPublish(context, plan);
}

void WarnSharedPython(const std::string& reason) {
    std::cerr << "共享 Python 环境尚未就绪，Agent 可按需检查并修复：" << reason << std::endl;
}

void PrepareSharedPython(const Layout& layout, const EnvironmentSnapshot& snapshot) {
    // 向导没有 Win7 专用目标，共享 Python 始终受支持；任何失败都不影响已提交的环境。
    try {
        std::optional<fs::path> uv;
        for (const auto& component : snapshot.components) {
            if (component.componentId != "uv") continue;
            const auto entry = component.entrypoints.find("uv");
            if (entry != component.entrypoints.end()) uv = FromSlash(layout.root, entry->second);
        }
        if (!uv) {
            WarnSharedPython("共享 Python 初始化缺少受管 uv 入口");
            return;
        }
        const auto reason = EnsureSharedPython(layout.runtime, *uv, [](const std::string& message) {
            std::cerr << message << std::endl;
            progress::Event("uv", "verifying", 0, 0);
            EmitLine(Json{{"componentId", "uv"}, {"phase", "health_check"}, {"message", message}});
        });
        if (!reason.empty()) WarnSharedPython(reason);
    } catch (const std::exception& error) {
        WarnSharedPython(error.what());
    }
}

}

// ---------------------------------------------------------------- 请求与计划校验

std::string InstallationId(const Layout& layout) {
    const auto path = layout.inventory / "installation-id";
    try {
        const auto value = Trim(ReadFileBytes(path, 4096));
        if (value.size() >= 8 && value.size() <= 128) return value;
    } catch (const std::exception&) {
        // 标识缺失或不可读时重新生成。
    }
    const auto value = NewUuid(false);
    RetryFile("写入安装标识", path, [&] { WriteFileBytes(path, value); });
    return value;
}

ResolveRequest BuildResolveRequest(const Layout& layout, const std::string& version, std::vector<InventoryEntry> inventory) {
    const auto platform = CurrentPlatformIds();
    ResolveRequest request;
    request.osVersion = CurrentOsVersion();
    request.installationId = InstallationId(layout);
    request.clientVersion = version;
    request.pcVersion = version;
    request.target = platform.target;
    request.arch = platform.arch;
    request.inventory = std::move(inventory);
    return request;
}

void ValidateAction(const EnvironmentAction& action) {
    RequireComponent(action.componentId, action.version, action.artifact.minOsVersion);
    SafeSegment(action.componentId, "component");
    SafeSegment(action.version, "version");
    if (action.action != "keep" && action.action != "install" && action.action != "update")
        throw Error("", "unsupported environment action");
    static const std::set<std::string> kinds{"binary", "zip", "tar_gz", "tar_xz", "npm_runtime_bundle_zip",
        "npm_runtime_bundle_tar_gz", "uvx_runtime_bundle_zip", "uvx_runtime_bundle_tar_gz"};
    if (!kinds.count(action.artifact.packageKind)) throw Error("", "unsupported environment package kind");
    const auto& artifact = action.artifact;
    const bool hex = artifact.sha256.size() == 64 &&
        std::all_of(artifact.sha256.begin(), artifact.sha256.end(),
            [](unsigned char c) { return std::isxdigit(c) != 0; });
    if (ParseU64(artifact.versionId) == 0 || ParseU64(artifact.artifactId) == 0 || artifact.size == 0 || !hex ||
        artifact.sha256 != LowerAscii(artifact.sha256))
        throw Error("", "environment artifact integrity metadata is invalid");
}

void ValidatePlan(const EnvironmentPlan& plan, const std::string& appVersion, const std::string& target,
    const std::string& arch) {
    if (ParseU64(plan.planId) == 0 || plan.catalogRevision == 0 || plan.bindingRevision == 0 ||
        plan.pcVersion != appVersion || plan.target != target || plan.arch != arch || plan.actions.empty())
        throw Error("", "Fusion environment plan does not match this installation");
}

bool IsRetiredComponent(const std::string& componentId) {
    // environment-maintainer 就是助手本体；由向导接管后不能再装回用户目录。
    return componentId == "agent-reach" || componentId == "opencli" || componentId == "environment-maintainer";
}

void RetireComponents(EnvironmentPlan& plan) {
    plan.actions.erase(std::remove_if(plan.actions.begin(), plan.actions.end(),
        [](const EnvironmentAction& action) { return IsRetiredComponent(action.componentId); }), plan.actions.end());
}

// ---------------------------------------------------------------- 准备

PreparedState PrepareComponents(const PrepareContext& context, const EnvironmentPlan& plan) {
    PreparedState state;
    state.transactionId = context.transaction;
    state.planId = plan.planId;
    state.pcVersion = plan.pcVersion;
    state.catalogRevision = plan.catalogRevision;
    state.bindingRevision = plan.bindingRevision;
    state.target = plan.target;
    state.arch = plan.arch;
    state.createdAt = NowRfc3339();
    state.components = PrepareComponentsInternal(context, plan);
    return state;
}

std::string PrepareAndPublish(const PrepareContext& context, const EnvironmentPlan& plan) {
    const auto state = PrepareComponents(context, plan);
    WriteJson(context.layout.TransactionDir(context.transaction) / "prepared.json", ToJson(state));
    const auto pending = context.layout.PendingTransaction();
    RetryFile("写入待提交环境事务", pending, [&] { WriteFileBytes(pending, context.transaction); });
    Emit("environment", "prepared", 0, 0);
    progress::Prepared(context.transaction);
    return context.transaction;
}

std::string Prepare(const std::string& appVersion) {
    return PrepareSelected(appVersion, false, std::nullopt);
}

std::string PrepareRepair(const std::string& appVersion, const std::optional<std::vector<std::string>>& components) {
    return PrepareSelected(appVersion, true, components);
}

// ---------------------------------------------------------------- 提交

void CommitLocked(const Layout& layout, const std::optional<std::string>& transaction) {
    auto id = transaction ? *transaction : std::string();
    if (!transaction) {
        try {
            id = Trim(ReadFileBytes(layout.PendingTransaction(), 4096));
        } catch (const std::exception&) {
            id.clear();
        }
    }
    if (id.empty()) throw Error("", "no prepared environment transaction is available");
    SafeSegment(id, "transaction");
    const auto state = ReadPrepared(layout, id);
    progress::Committing(state.components.size());
    if (state.transactionId != id) throw Error("", "prepared environment transaction identity does not match");
    EnvironmentSnapshot snapshot;
    snapshot.schemaVersion = 1;
    snapshot.generation = state.transactionId;
    snapshot.pcVersion = state.pcVersion;
    snapshot.catalogRevision = state.catalogRevision;
    snapshot.bindingRevision = state.bindingRevision;
    snapshot.target = state.target;
    snapshot.arch = state.arch;
    snapshot.createdAt = NowRfc3339();
    std::vector<std::string> selected;
    for (const auto& entry : state.components) selected.push_back(entry.component.componentId);
    snapshot.selectedComponents = std::move(selected);
    for (const auto& entry : state.components) {
        snapshot.components.push_back(entry.component);
        driver::ValidateRecord(entry.component, entry.staged);
        RequireComponent(entry.component.componentId, entry.component.version, entry.component.minOsVersion);
    }
    InstallMaintenance(layout, state);
    ActivateCommit(layout, state, snapshot);
    // 旧助手与已退役组件在新清单生效后再清除；激活失败时保留现场供恢复使用。
    RemoveRetiredHelpers(layout);
    PrepareSharedPython(layout, snapshot);
    // 待提交指针只在仍指向本事务时清理。
    try {
        if (Trim(ReadFileBytes(layout.PendingTransaction(), 4096)) == id) RemoveFile(layout.PendingTransaction());
    } catch (const std::exception&) {
        // 指针已被其他事务接管或不可读，保持原样。
    }
    Emit("environment", "committed", 0, 0);
}

void Commit(const std::optional<std::string>& transaction) {
    const auto layout = Layout::Resolve();
    layout.Ensure();
    const auto lock = EnvironmentLock(layout);
    CommitLocked(layout, transaction);
}

void RecoverTransaction(const std::string& transaction) {
    const auto layout = Layout::Resolve();
    layout.Ensure();
    const auto lock = EnvironmentLock(layout);
    SafeSegment(transaction, "transaction");
    journal::Recover(layout, transaction);
    try {
        RemoveAll(layout.TransactionDir(transaction));
    } catch (const std::exception&) {
        // 暂存目录保留，等待下次清理。
    }
    try {
        if (Trim(ReadFileBytes(layout.PendingTransaction(), 4096)) == transaction)
            RemoveFile(layout.PendingTransaction());
    } catch (const std::exception&) {
        // 指针不属于本事务时保持原样。
    }
    Emit("environment", "recovered", 0, 0);
}

unsigned Diagnose() {
    const auto layout = Layout::Resolve();
    const auto snapshot = LoadCurrent(layout);
    if (!snapshot) {
        EmitLine(Json{{"status", "missing"}});
        return 10;
    }
    std::vector<std::string> failures;
    for (const auto& component : snapshot->components)
        if (!VerifyComponent(layout, component)) failures.push_back(component.componentId);
    EmitLine(Json{{"status", failures.empty() ? "healthy" : "corrupt"}, {"components", failures}});
    return failures.empty() ? 0 : 10;
}

}
