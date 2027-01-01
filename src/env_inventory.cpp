#include "env.h"
#include <algorithm>
#include <fstream>
#include <set>
#include <utility>

namespace setup::env {
namespace {

// 不跟随链接；符号链接只记录不递归，避免走出组件目录。
std::vector<fs::path> WalkEntries(const fs::path& root) {
    std::vector<fs::path> entries;
    std::vector<fs::path> directories{root};
    for (std::size_t index = 0; index < directories.size(); ++index) {
        std::error_code error;
        fs::directory_iterator iterator(directories[index], error);
        if (error) throw FileFailure("读取组件目录", directories[index], error.value());
        std::vector<fs::path> children;
        for (; iterator != fs::directory_iterator(); iterator.increment(error)) {
            if (error) throw FileFailure("读取组件目录", directories[index], error.value());
            const auto path = iterator->path();
            std::error_code statusError;
            const auto status = iterator->symlink_status(statusError);
            if (statusError) throw FileFailure("读取组件条目", path, statusError.value());
            if (fs::is_symlink(status)) {
                entries.push_back(path);
                continue;
            }
            if (fs::is_directory(status)) {
                children.push_back(path);
                continue;
            }
            if (fs::is_regular_file(status)) entries.push_back(path);
        }
        directories.insert(directories.end(), children.begin(), children.end());
    }
    return entries;
}

std::string Basename(const std::string& lower) {
    const auto slash = lower.rfind('/');
    return slash == std::string::npos ? lower : lower.substr(slash + 1);
}

std::size_t SlashCount(const std::string& value) {
    return static_cast<std::size_t>(std::count(value.begin(), value.end(), '/'));
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsOpenComputerUseEntrypoint(const std::string& lower) {
    const auto platform = CurrentPlatformIds();
    if (platform.target == "windows") {
        if (platform.arch == "aarch64") return EndsWith(lower, "dist/windows/arm64/open-computer-use.exe");
        if (platform.arch == "x86_64") return EndsWith(lower, "dist/windows/amd64/open-computer-use.exe");
        // 目前没有经过验证的 32 位 open-computer-use 制品。
        return false;
    }
    if (platform.target == "linux") {
        return EndsWith(lower, platform.arch == "aarch64" ? "dist/linux/arm64/open-computer-use"
                                                         : "dist/linux/amd64/open-computer-use");
    }
    if (platform.target == "darwin")
        return EndsWith(lower, "open computer use.app/contents/macos/opencomputeruse");
    return false;
}

void AddEntrypoint(const std::string& component, const std::string& lower, const std::string& relative,
    std::map<std::string, std::string>& values) {
    const auto file = Basename(lower);
    const char* name = nullptr;
    if (component == "node") {
        if (file == "node.exe") name = "node";
        else if (file == "npm.cmd") name = "npm";
        else if (file == "npx.cmd") name = "npx";
    } else if (component == "git") {
        if (EndsWith(lower, "cmd/git.exe") || EndsWith(lower, "bin/git")) name = "git";
    } else if (component == "uv") {
        if (file == "uv" || file == "uv.exe") name = "uv";
        else if (file == "uvx" || file == "uvx.exe") name = "uvx";
    } else if (component == "chromix") {
        if (file == "chrome" || file == "chrome.exe" || file == "chromium") name = "chromix";
    } else if (component == "agent-browser") {
        if (file.find("agent-browser") != std::string::npos) name = "agent-browser";
    } else if (component == "officecli") {
        if (file.find("officecli") != std::string::npos) name = "officecli";
    } else if (component == "agent-reach") {
        if (EndsWith(lower, "bin/agent-reach") || EndsWith(lower, "bin/agent-reach.cmd")) name = "agent-reach";
    } else if (component == "open-computer-use") {
        if (IsOpenComputerUseEntrypoint(lower)) name = "open-computer-use";
    } else if (component == "cua-driver") {
        if (file == "cua-driver" || file == "cua-driver.exe") name = "cua-driver";
    }
    if (!name) return;
    const auto found = values.find(name);
    if (found == values.end()) {
        values.emplace(name, relative);
        return;
    }
    // Node 发行包内同名脚本有多份，保留最浅的一层。
    if (component == "node" && SlashCount(relative) < SlashCount(found->second)) found->second = relative;
}

std::map<std::string, std::string> DiscoverEntrypoints(const std::string& component, const fs::path& root,
    const std::vector<fs::path>& entries) {
    std::map<std::string, std::string> values;
    std::vector<std::string> relatives;
    relatives.reserve(entries.size());
    for (const auto& path : entries) {
        if (fs::is_symlink(path)) {
            // macOS 的 Node 发行包中 npm/npx 是指向包内脚本的符号链接。
#ifndef __APPLE__
            continue;
#else
            if (!IsRegularFile(path)) continue;
#endif
        }
        relatives.push_back(SlashRelative(root, path));
    }
    // 固定按路径顺序挑选，结果与文件系统遍历顺序无关。
    std::sort(relatives.begin(), relatives.end());
    for (const auto& relative : relatives) AddEntrypoint(component, LowerAscii(relative), relative, values);
    return values;
}

// 只忽略存在受摘要保护源码的 CPython 缓存，不放过无源码的字节码或其他组件文件。
std::optional<std::string> CachedSource(const std::string& relative) {
    const auto parts = Split(relative, '/');
    if (parts.size() < 3 || parts.front() != "python") return std::nullopt;
    const auto& file = parts.back();
    if (file.size() < 5 || file.compare(file.size() - 4, 4, ".pyc") != 0) return std::nullopt;
    if (parts[parts.size() - 2] != "__pycache__") return std::nullopt;
    const auto stem = file.substr(0, file.size() - 4);
    const auto marker = stem.find(".cpython-");
    if (marker == std::string::npos) return std::nullopt;
    std::string source;
    for (std::size_t index = 0; index + 2 < parts.size(); ++index) {
        if (!source.empty()) source += '/';
        source += parts[index];
    }
    source += "/" + stem.substr(0, marker) + ".py";
    return source;
}

void CheckFile(const fs::path& root, const FileRecord& record, bool fullCheck) {
    const auto path = FromSlash(root, record.path);
    if (record.linkTarget) {
        std::error_code error;
        const auto status = fs::symlink_status(path, error);
        if (error) throw FileFailure("读取组件链接", path, error.value());
        const auto target = fs::read_symlink(path, error);
        if (error) throw FileFailure("读取组件链接目标", path, error.value());
        if (!fs::is_symlink(status) || target.generic_u8string() != *record.linkTarget)
            throw Error("", "已安装组件链接校验失败：" + record.path);
        return;
    }
    std::error_code error;
    const auto status = fs::status(path, error);
    if (error) throw FileFailure("读取已安装组件文件", path, error.value());
    if (!fs::is_regular_file(status)) throw Error("", "已安装组件文件校验失败：" + record.path);
    const auto size = fs::file_size(path, error);
    if (error || static_cast<std::uint64_t>(size) != record.size)
        throw Error("", "已安装组件文件校验失败：" + record.path);
    if (fullCheck && HashFilePath(path) != record.sha256)
        throw Error("", "已安装组件文件校验失败：" + record.path);
}

void CheckEntrypoints(const fs::path& root, const InstalledComponent& component, bool fullCheck) {
    for (const auto& [name, relative] : component.entrypoints) {
        // 只查内存中的安装记录，不扫描目录，也不读取已有文件内容。
        const auto found = std::find_if(component.files.begin(), component.files.end(),
            [&](const FileRecord& record) { return record.path == relative; });
        if (found == component.files.end()) throw Error("", "组件入口缺少校验记录：" + name);
        if (!fullCheck) CheckFile(root, *found, false);
        if (!IsRegularFile(FromSlash(root, relative))) throw Error("", "已安装组件入口缺失：" + name);
    }
}

void CheckComponentTree(const Layout& layout, const InstalledComponent& component, bool fullCheck) {
    const auto root = FromSlash(layout.root, component.relativePath);
    if (!IsDirectory(root) || component.files.empty() || component.entrypoints.empty())
        throw Error("", "组件目录或安装记录缺失");
    ValidateEntrypoints(component.componentId, component.entrypoints);
    driver::ValidateRecord(component, false);
    if (fullCheck) {
        for (const auto* record : ImmutableRecords(component.componentId, component.files))
            CheckFile(root, *record, true);
    }
    CheckEntrypoints(root, component, fullCheck);
}

InventoryEntry EntryFor(const Layout& layout, const InstalledComponent& component, bool fullCheck) {
    InventoryEntry entry;
    entry.componentKey = component.componentId;
    entry.componentKind = component.componentKind;
    entry.currentVersion = component.version;
    entry.sha256 = component.artifactSha256;
    entry.healthy = false;
    try {
        CheckComponent(layout, component, fullCheck);
        entry.healthy = true;
    } catch (const std::exception&) {
        entry.healthy = false;
    }
    return entry;
}

std::optional<EnvironmentSnapshot> ReadSnapshot(const fs::path& path, bool quarantineInvalid) {
    if (!PathExists(path)) return std::nullopt;
    // 读取失败按原样上抛；只有内容损坏才在修复入口隔离。
    const auto bytes = ReadFileBytes(path, 64 * MiB);
    try {
        return SnapshotFromJson(Json::parse(bytes));
    } catch (const std::exception&) {
        if (!quarantineInvalid) throw;
        // 清单损坏时保留现场，修复入口重新生成。
        const auto backup = Layout::Resolve().quarantine /
            fs::u8path("environment-current-" + NewUuid(false) + ".json");
        CreateDirectories(backup.parent_path());
        RetryFile("隔离损坏的环境清单", backup, [&] { RenamePath(path, backup); });
        return std::nullopt;
    }
}

}

DescribeResult DescribeComponent(const Layout& layout, const std::string& componentId, const fs::path& root) {
    const auto entries = WalkEntries(root);
    std::vector<FileRecord> records;
    records.reserve(entries.size());
    for (const auto& path : entries) {
        FileRecord record;
        record.path = SlashRelative(root, path);
        if (fs::is_symlink(path)) {
            std::error_code error;
            const auto target = fs::read_symlink(path, error);
            if (error) throw FileFailure("读取组件链接目标", path, error.value());
            record.linkTarget = target.generic_u8string();
        } else {
            record.size = FileSize(path);
            record.sha256 = HashFilePath(path);
        }
        records.push_back(std::move(record));
    }
    std::sort(records.begin(), records.end(),
        [](const FileRecord& left, const FileRecord& right) { return left.path < right.path; });
    if (records.empty()) throw Error("", "暂存的组件不包含任何文件");
    auto entrypoints = DiscoverEntrypoints(componentId, root, entries);
    ValidateEntrypoints(componentId, entrypoints);
    for (const auto& [name, relative] : entrypoints) {
        (void)name;
        if (!IsRegularFile(FromSlash(root, relative))) throw Error("", "组件入口缺失");
    }
    (void)SlashRelative(layout.root, root);
    DescribeResult result;
    for (const auto* record : ImmutableRecords(componentId, records)) result.files.push_back(*record);
    result.entrypoints = std::move(entrypoints);
    return result;
}

std::optional<EnvironmentSnapshot> LoadCurrent(const Layout& layout) {
    return ReadSnapshot(layout.CurrentSnapshot(), false);
}

std::optional<EnvironmentSnapshot> LoadCurrentForRepair(const Layout& layout) {
    return ReadSnapshot(layout.CurrentSnapshot(), true);
}

std::optional<std::string> CurrentPcVersion() {
    try {
        const auto layout = Layout::Resolve();
        const auto snapshot = LoadCurrent(layout);
        if (!snapshot) return std::nullopt;
        return snapshot->pcVersion;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void CheckComponent(const Layout& layout, const InstalledComponent& component, bool fullCheck) {
    RequireComponent(component.componentId, component.version, component.minOsVersion);
    RequireGitProfile(component.componentId, component.entrypoints.count(BasicGitEntrypoint) > 0);
    CheckComponentTree(layout, component, fullCheck);
}

bool VerifyComponent(const Layout& layout, const InstalledComponent& component) {
    try {
        CheckComponent(layout, component, true);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::vector<InventoryEntry> InstallationInventory(const Layout& layout,
    const std::optional<EnvironmentSnapshot>& snapshot, bool fullCheck) {
    std::vector<InventoryEntry> entries;
    const auto platform = CurrentPlatformIds();
    if (!snapshot || snapshot->target != platform.target || snapshot->arch != platform.arch) return entries;
    for (const auto& component : snapshot->components) {
        Emit(component.componentId, "checking", 0, 0);
        entries.push_back(EntryFor(layout, component, fullCheck));
    }
    return entries;
}

std::vector<InventoryEntry> SelectedInstallationInventory(const Layout& layout,
    const std::optional<EnvironmentSnapshot>& snapshot, const std::vector<std::string>& components) {
    std::vector<InventoryEntry> entries;
    const auto platform = CurrentPlatformIds();
    if (!snapshot || snapshot->target != platform.target || snapshot->arch != platform.arch) return entries;
    for (const auto& component : snapshot->components) {
        const auto selected = std::find(components.begin(), components.end(), component.componentId) != components.end();
        if (selected) Emit(component.componentId, "checking", 0, 0);
        entries.push_back(EntryFor(layout, component, selected));
    }
    return entries;
}

void WriteJson(const fs::path& path, const Json& value) {
    const auto parent = path.parent_path();
    if (parent.empty()) throw Error("", "清单路径缺少父目录");
    RetryFile("创建清单目录", parent, [&] { CreateDirectories(parent); });
    const auto temporary = parent / fs::u8path(path.filename().u8string() + ".tmp-" + NewUuid(true));
    try {
        WriteFileBytes(temporary, value.dump(2));
        RetryFile("发布清单", path, [&] { ReplaceFileAtomic(temporary, path); });
    } catch (...) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw;
    }
}

PreparedState ReadPrepared(const Layout& layout, const std::string& transaction) {
    const auto path = layout.TransactionDir(transaction) / "prepared.json";
    return PreparedFromJson(Json::parse(ReadFileBytes(path, 64 * MiB)));
}

std::vector<const FileRecord*> ImmutableRecords(const std::string& componentId, const std::vector<FileRecord>& records) {
    const bool pythonRuntime = componentId == "agent-reach";
    std::set<std::string> sources;
    if (pythonRuntime) {
        for (const auto& record : records) {
            if (!record.linkTarget && !record.sha256.empty()) sources.insert(record.path);
        }
    }
    std::vector<const FileRecord*> result;
    result.reserve(records.size());
    for (const auto& record : records) {
        if (!pythonRuntime) {
            result.push_back(&record);
            continue;
        }
        const auto source = CachedSource(record.path);
        if (source && sources.count(*source)) continue;
        result.push_back(&record);
    }
    return result;
}

void ValidateEntrypoints(const std::string& component, const std::map<std::string, std::string>& values) {
    static const std::map<std::string, std::vector<std::string>> required{
        {"node", {"node", "npm", "npx"}},
        {"git", {"git"}},
        {"uv", {"uv", "uvx"}},
        {"chromix", {"chromix"}},
        {"agent-browser", {"agent-browser"}},
        {"officecli", {"officecli"}},
        {"agent-reach", {"agent-reach"}},
        {"open-computer-use", {"open-computer-use"}},
        {"cua-driver", {"cua-driver"}},
    };
    const auto found = required.find(component);
    if (found == required.end()) return;
    for (const auto& name : found->second) {
        if (!values.count(name)) throw Error("", "组件 " + component + " 缺少必需入口：" + name);
    }
}

}
