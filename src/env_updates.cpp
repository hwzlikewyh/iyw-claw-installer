#include "env.h"
#include <algorithm>
#include <iostream>

namespace setup::env {
namespace {

struct CheckContext {
    const Layout& layout;
    const ResolveRequest& request;
    const std::optional<EnvironmentSnapshot>& current;
};

bool Updatable(const CheckContext& check, const EnvironmentAction& action) {
    return action.action == "update" && driver::Compatible(action) &&
        std::any_of(check.request.inventory.begin(), check.request.inventory.end(),
            [&](const InventoryEntry& item) {
                return item.componentKey == action.componentId && item.active && item.healthy && !item.pinned &&
                    item.currentVersion != action.version;
            });
}

const EnvironmentAction& Selected(const CheckContext& check, const EnvironmentPlan& plan, const std::string& id,
    const std::string& expected) {
    const auto found = std::find_if(plan.actions.begin(), plan.actions.end(),
        [&](const EnvironmentAction& item) { return item.componentId == id; });
    if (found == plan.actions.end()) throw Error("", "组件没有可用版本");
    ValidateAction(*found);
    if (found->version != expected || !Updatable(check, *found)) throw Error("", "组件版本已变化，请重新检查");
    return *found;
}

bool DriverReady(const CheckContext& check, const EnvironmentPlan& plan) {
    const auto found = std::find_if(plan.actions.begin(), plan.actions.end(),
        [](const EnvironmentAction& item) { return item.componentId == driver::Id; });
    if (found == plan.actions.end()) throw Error("", "当前应用尚未绑定电脑操作驱动，请检查应用更新");
    ValidateAction(*found);
    driver::Validate(*found);
    return std::any_of(check.request.inventory.begin(), check.request.inventory.end(),
        [&](const InventoryEntry& entry) {
            return entry.componentKey == driver::Id && entry.active && entry.healthy &&
                entry.currentVersion == found->version && entry.sha256 == found->artifact.sha256;
        });
}

void Report(const CheckContext& check, const EnvironmentPlan& plan) {
    Json items = Json::array();
    for (const auto& action : plan.actions) {
        ValidateAction(action);
        items.push_back(Json{{"id", action.componentId}, {"version", action.version},
            {"update", Updatable(check, action)}, {"optional", action.optional},
            {"install", action.action == "install"}, {"compatible", driver::Compatible(action)}});
    }
    // 应用侧按行前缀解析，不能走进度行通道。
    std::cout << "IYW_UPDATES=" << items.dump() << std::endl;
}

std::string PrepareUpdate(const CheckContext& check, EnvironmentPlan plan, const std::string& id) {
    const auto& local = check.current->components;
    // 单项更新不得悄悄丢弃其他已安装组件，也不补装未选择的可选项。
    plan.actions.erase(std::remove_if(plan.actions.begin(), plan.actions.end(),
        [&](const EnvironmentAction& action) {
            return action.componentId != id &&
                std::none_of(local.begin(), local.end(),
                    [&](const InstalledComponent& item) { return item.componentId == action.componentId; });
        }), plan.actions.end());
    // 已退役组件不再由计划提供；旧清单里的残留随本次提交一并消失，不阻塞单项更新。
    const auto retained = std::count_if(local.begin(), local.end(),
        [](const InstalledComponent& item) { return !IsRetiredComponent(item.componentId); });
    for (const auto& item : local) {
        if (IsRetiredComponent(item.componentId)) continue;
        const auto present = std::any_of(plan.actions.begin(), plan.actions.end(),
            [&](const EnvironmentAction& action) { return action.componentId == item.componentId; });
        if (!present) throw Error("", "环境计划不完整，请改用运行环境修复");
    }
    const auto platform = CurrentPlatformIds();
    const std::vector<std::string> selected{id};
    const std::optional<std::vector<std::string>> selection{selected};
    const auto transaction = NewUuid(true);
    const PrepareContext context{check.layout, transaction, platform.platform, check.current,
        check.request.inventory, selection, false};
    progress::Plan(plan.actions);
    const auto installing = std::none_of(local.begin(), local.end(),
        [&](const InstalledComponent& item) { return item.componentId == id; });
    const auto expected = static_cast<std::size_t>(retained) + (installing ? 1 : 0);
    const auto state = PrepareComponents(context, plan);
    const auto target = std::find_if(state.components.begin(), state.components.end(),
        [&](const PreparedComponent& item) { return item.staged && item.component.componentId == id; });
    if (state.components.size() != expected || target == state.components.end())
        throw Error("", "目标组件未准备好，已保留原运行环境");
    WriteJson(check.layout.TransactionDir(transaction) / "prepared.json", ToJson(state));
    return transaction;
}

std::optional<std::string> Execute(const CheckContext& check, const EnvironmentPlan& plan, const std::string& command,
    const std::optional<std::string>& component, const std::optional<std::string>& expected) {
    if (command == "check-updates") {
        Report(check, plan);
        return std::nullopt;
    }
    std::string id;
    if (command == "install-computer-driver") {
        if (DriverReady(check, plan)) return std::nullopt;
        id = driver::Id;
    } else {
        if (!component) throw Error("", "component is required");
        if (!expected) throw Error("", "expected version is required");
        const auto& action = Selected(check, plan, *component, *expected);
        if (command == "cache-update") {
            EnsureCached(check.layout.runtime / "cache/downloads", action.artifact, action.componentId);
            return std::nullopt;
        }
        id = *component;
    }
    if (PathExists(check.layout.PendingTransaction())) throw Error("", "已有安装事务等待完成，请稍后重试");
    return PrepareUpdate(check, plan, id);
}

}

void RunUpdates(const std::string& version, const std::string& command,
    const std::optional<std::string>& component, const std::optional<std::string>& expected) {
    const auto layout = Layout::Resolve();
    layout.Ensure();
    const auto lock = EnvironmentLock(layout);
    const auto current = LoadCurrent(layout);
    if (!current) throw Error("", "请先修复运行环境");
    const std::vector<std::string> driverSelection{driver::Id};
    const auto inventory = command == "install-computer-driver"
        ? SelectedInstallationInventory(layout, current, driverSelection)
        : InstallationInventory(layout, current, false);
    const auto request = BuildResolveRequest(layout, version, inventory);
    if (current->target != request.target || current->arch != request.arch || current->pcVersion != version)
        throw Error("", "环境清单与当前应用不匹配，请先修复运行环境");
    auto plan = ResolvePlan(request);
    ValidatePlan(plan, version, request.target, request.arch);
    RetireComponents(plan);
    const std::optional<std::vector<std::string>> none;
    ApplyBrowserSelection(plan, layout, current, none);
    const CheckContext check{layout, request, current};
    if (const auto transaction = Execute(check, plan, command, component, expected))
        CommitLocked(layout, transaction);
}

}
