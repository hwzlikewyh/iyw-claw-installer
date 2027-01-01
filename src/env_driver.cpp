#include "env.h"
#include <algorithm>
#include <array>

namespace setup::env {
namespace {

struct DriverPin {
    const char* platform;
    const char* url;
    const char* archiveSha256;
    const char* executableSha256;
};

// 与主程序共用同一份固定清单；升级时必须同步更新。
constexpr DriverPin DriverPins[] = {
    {"darwin-aarch64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-darwin-universal-binary.tar.gz",
        "e76bb4bda0a75246a23b89bf8145975d622545f9a0c79b6e00ef2eba7d34a24d",
        "05a72258b0dd58bcc2fca04f02f3e2506b3b87443b86494f0a6e256e3860b9f9"},
    {"darwin-x86_64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-darwin-universal-binary.tar.gz",
        "e76bb4bda0a75246a23b89bf8145975d622545f9a0c79b6e00ef2eba7d34a24d",
        "05a72258b0dd58bcc2fca04f02f3e2506b3b87443b86494f0a6e256e3860b9f9"},
    {"linux-aarch64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-linux-arm64-binary.tar.gz",
        "3891e5b76ecb86f8247401942aecf3a82b31945206a0191abf8e8754fc104003",
        "7f9c6ba7a48b3931a6209197173f4c61c4049e52c998396e322e3c213577183d"},
    {"linux-x86_64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-linux-x86_64-binary.tar.gz",
        "80206d5a4573f9f8ed033dcadb5b2ceb35fc0b74bfd3074756f609b5c8bed131",
        "1f3b26a37d0c28bd5d565d567fce7d645bbc9c8dcb3f534addb1f0f791329d6e"},
    {"windows-aarch64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-windows-arm64-binary.zip",
        "eb7b1fbc833bce6b3f945f1b87991db46761fc86867047ee725ef019e38ffcad",
        "186b563a94a6f1522f86ee9c6909d41dc08c6b9fcdb1bd75d29ed48029031754"},
    {"windows-x86_64",
        "https://github.com/trycua/cua/releases/download/cua-driver-rs-v0.87.0/cua-driver-rs-0.87.0-windows-x86_64-binary.zip",
        "5a0ceb799f8d7660f9479e47ade86c0c8b255886147d075bcec2581b87d63f78",
        "4b90fd6bd42090d3fe168d0f9831f43144c51302d6c60ddf6b0054be649f9d57"},
};

const DriverPin* CurrentPin() {
    const auto platform = CurrentPlatformIds().platform;
    for (const auto& pin : DriverPins) {
        if (platform == pin.platform) return &pin;
    }
    return nullptr;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

}

namespace driver {

bool Compatible(const EnvironmentAction& action) {
    if (action.componentId != Id) return true;
    const auto* pin = CurrentPin();
    if (!pin) return false;
    const std::string url(pin->url);
    const std::string kind = EndsWith(url, ".zip") ? "zip" : "tar_gz";
    return action.version == Version && action.artifact.sha256 == pin->archiveSha256 &&
        action.artifact.packageKind == kind;
}

void Validate(const EnvironmentAction& action) {
    if (!Compatible(action)) throw Error("", "cua-driver 分发版本或归档与当前应用不匹配，请检查环境绑定");
}

void ValidateRecord(const InstalledComponent& component, bool staged) {
    // 旧版库存可以参与升级；新制品及已标为本版的入口记录必须匹配固定摘要。
    if (component.componentId != Id || (!staged && component.version != Version)) return;
    const auto* pin = CurrentPin();
    if (!pin) throw Error("", "当前平台不支持 cua-driver");
    const auto entrypoint = component.entrypoints.find(Id);
    if (entrypoint == component.entrypoints.end()) throw Error("", "缺少 cua-driver 入口");
    const auto entry = std::find_if(component.files.begin(), component.files.end(),
        [&](const FileRecord& file) { return file.path == entrypoint->second; });
    const bool matches = component.version == Version && component.artifactSha256 == pin->archiveSha256 &&
        entry != component.files.end() && !entry->linkTarget && entry->sha256 == pin->executableSha256;
    if (!matches) throw Error("", "cua-driver 安装记录与当前应用的固定版本或摘要不匹配");
}

void Remove() {
    const auto layout = Layout::Resolve();
    layout.Ensure();
    const auto lock = EnvironmentLock(layout);
    auto snapshot = LoadCurrent(layout);
    if (!snapshot) return;
    std::vector<fs::path> removed;
    for (const auto& component : snapshot->components) {
        if (component.componentId != Id) continue;
        removed.push_back(FromSlash(layout.root, component.relativePath));
    }
    if (removed.empty()) return;
    snapshot->components.erase(std::remove_if(snapshot->components.begin(), snapshot->components.end(),
        [](const InstalledComponent& component) { return component.componentId == Id; }), snapshot->components.end());
    snapshot->generation = NewUuid(true);
    snapshot->createdAt = NowRfc3339();
    // 先发布新清单再清理组件；写清单失败时不会破坏现有驱动。
    WriteJson(layout.inventory / "environments" / fs::u8path(snapshot->generation + ".json"), ToJson(*snapshot));
    WriteJson(layout.CurrentSnapshot(), ToJson(*snapshot));
    for (const auto& path : removed) {
        // 清单只决定组件身份，删除范围仍受固定受管目录约束。
        const auto relative = path.lexically_relative(layout.runtime / Id);
        if (!relative.empty() && *relative.begin() != ".." && IsDirectory(path)) RemoveAll(path);
    }
    Emit(Id, "committed", 0, 0);
}

}

}
