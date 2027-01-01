#include "env.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>

namespace setup::env {
namespace {

constexpr char MacOsBaseline[] = "11.0";
constexpr char MacOsLegacyBaseline[] = "13.5";

// 与主程序共用的版本比较；格式或范围无效时按助手语义报错。
std::array<unsigned, 3> VersionParts(const std::string& value) {
    std::array<unsigned, 3> result{};
    const auto parts = Split(value, '.');
    if (parts.size() < 2 || parts.size() > 3) throw Error("", "系统版本格式无效");
    for (std::size_t index = 0; index < parts.size(); ++index) {
        const auto& part = parts[index];
        if (part.empty() || !std::all_of(part.begin(), part.end(),
                [](unsigned char c) { return c >= '0' && c <= '9'; }))
            throw Error("", "系统版本格式无效");
        std::uint64_t parsed = 0;
        for (const char digit : part) {
            parsed = parsed * 10 + static_cast<std::uint64_t>(digit - '0');
            if (parsed > 0xffffffffULL) throw Error("", "系统版本超出有效范围");
        }
        result[index] = static_cast<unsigned>(parsed);
    }
    return result;
}

const char* NodeMinimum(const std::string& version) {
    const auto major = version.substr(0, version.find('.'));
    return major == "20" || major == "22" ? MacOsBaseline : MacOsLegacyBaseline;
}

std::string Trim(const std::string& value) {
    std::size_t start = 0, end = value.size();
    while (start < end && std::isspace(static_cast<unsigned char>(value[start]))) ++start;
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
    return value.substr(start, end - start);
}

bool IsBrowserComponent(const std::string& id) { return id == "chromix" || id == "agent-browser"; }

#ifdef __APPLE__
std::string ReadMacOsVersion() {
    const auto log = fs::temp_directory_path() / fs::u8path("iyw-sw-vers-" + NewUuid(true) + ".log");
    std::string text;
    try {
        ProcessSpec spec;
        spec.executable = "/usr/bin/sw_vers";
        spec.arguments = {"-productVersion"};
        spec.log = log;
        spec.timeoutSeconds = 30;
        spec.set["SYSTEM_VERSION_COMPAT"] = "0";
        RunLogged(spec);
        text = ReadFileBytes(log, 4096);
    } catch (const std::exception&) {
        std::error_code ignored;
        fs::remove(log, ignored);
        throw Error("", "读取 macOS 产品版本失败");
    }
    std::error_code ignored;
    fs::remove(log, ignored);
    text = Trim(text);
    VersionParts(text);
    return text;
}
#endif

}

std::optional<std::string> CurrentOsVersion() {
#ifdef __APPLE__
    // 版本在一次运行内不变；读取失败不缓存，下次调用重新尝试。
    static std::mutex mutex;
    static std::optional<std::string> cached;
    std::lock_guard<std::mutex> guard(mutex);
    if (!cached) cached = ReadMacOsVersion();
    return cached;
#else
    return std::nullopt;
#endif
}

void RequireMacOs(const std::string& minimum) {
    const auto current = CurrentOsVersion();
    if (!current) return;
    const auto required = minimum.empty() ? std::string(MacOsLegacyBaseline) : minimum;
    if (VersionParts(*current) < VersionParts(required))
        throw Error("", "当前 macOS " + *current + " 不满足此组件要求的 macOS " + required + "+");
}

void RequireComponent(const std::string& component, const std::string& version, const std::string& minimum) {
    RequireMacOs(minimum);
    if (component == "node") RequireMacOs(NodeMinimum(version));
}

bool BasicGitOnly() {
    constexpr std::array<unsigned, 3> GitExtrasMinimum{12, 0, 0};
    const auto current = CurrentOsVersion();
    return current && VersionParts(*current) < GitExtrasMinimum;
}

void RequireGitProfile(const std::string& component, bool basic) {
    if (component == "git" && basic != BasicGitOnly())
        throw Error("", "Git 安装模式与当前系统不匹配，请修复运行环境");
}

void ApplyBrowserSelection(EnvironmentPlan& plan, const Layout& layout,
    const std::optional<EnvironmentSnapshot>& current, const std::optional<std::vector<std::string>>& repair) {
    const auto explicitSelection = repair && std::any_of(repair->begin(), repair->end(), IsBrowserComponent);
    bool enabled = false;
    try {
        const auto value = Json::parse(ReadFileBytes(layout.root / "preferences.json", 8 * MiB));
        const auto field = value.find("full_browser_enabled");
        enabled = field != value.end() && field->is_boolean() && field->get<bool>();
    } catch (const std::exception&) {
        // 偏好缺失或损坏时按未启用处理，不影响基础组件。
        enabled = false;
    }
    const auto installed = current && std::any_of(current->components.begin(), current->components.end(),
        [](const InstalledComponent& component) { return IsBrowserComponent(component.componentId); });
    if (explicitSelection) {
        for (const auto& id : {std::string("chromix"), std::string("agent-browser")}) {
            const auto present = std::any_of(plan.actions.begin(), plan.actions.end(),
                [&](const EnvironmentAction& action) { return action.componentId == id; });
            if (!present) throw Error("", "完整浏览器组件尚未发布：" + id);
        }
    }
    // 不篡改 Fusion 制品；只从已经验证的安装计划中选择本机要安装的组件。
    if (!explicitSelection && !enabled && !installed) {
        plan.actions.erase(std::remove_if(plan.actions.begin(), plan.actions.end(),
            [](const EnvironmentAction& action) { return IsBrowserComponent(action.componentId); }),
            plan.actions.end());
    }
}

}
