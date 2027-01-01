#include "env.h"
#include "release.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace setup::env {
namespace {

std::mutex& LineMutex() {
    static std::mutex mutex;
    return mutex;
}

// 回调在锁外取出再调用，避免回调内部读取进度时与状态锁互相等待。
struct Hooks {
    std::mutex mutex;
    std::function<void(const Json&)> lineSink;
    std::function<void()> tick;
};

Hooks& ProgressHooks() {
    static Hooks hooks;
    return hooks;
}

void NotifyTick() {
    std::function<void()> tick;
    {
        auto& hooks = ProgressHooks();
        std::lock_guard<std::mutex> guard(hooks.mutex);
        tick = hooks.tick;
    }
    if (tick) tick();
}

[[noreturn]] void ThrowFile(const char* action, const fs::path& path, const std::error_code& error) {
    throw FileFailure(action, path, error.value());
}

bool ParseUnsigned(const Json& value, std::uint64_t& out) {    if (!value.is_number_unsigned()) return false;
    out = value.get<std::uint64_t>();
    return true;
}

const Json& Field(const Json& value, const char* name) {
    const auto found = value.find(name);
    if (found == value.end()) throw Error("", std::string("环境数据缺少字段：") + name);
    return *found;
}

std::string StringField(const Json& value, const char* name) {
    const auto& field = Field(value, name);
    if (!field.is_string()) throw Error("", std::string("环境字段类型无效：") + name);
    return field.get<std::string>();
}

std::string OptionalStringField(const Json& value, const char* name) {
    const auto found = value.find(name);
    if (found == value.end() || found->is_null()) return {};
    if (!found->is_string()) throw Error("", std::string("环境字段类型无效：") + name);
    return found->get<std::string>();
}

std::uint64_t UnsignedField(const Json& value, const char* name) {
    std::uint64_t result = 0;
    if (!ParseUnsigned(Field(value, name), result)) throw Error("", std::string("环境字段类型无效：") + name);
    return result;
}

std::uint64_t OptionalUnsignedField(const Json& value, const char* name) {
    const auto found = value.find(name);
    if (found == value.end() || found->is_null()) return 0;
    std::uint64_t result = 0;
    if (!ParseUnsigned(*found, result)) throw Error("", std::string("环境字段类型无效：") + name);
    return result;
}

bool BoolField(const Json& value, const char* name) {
    const auto& field = Field(value, name);
    if (!field.is_boolean()) throw Error("", std::string("环境字段类型无效：") + name);
    return field.get<bool>();
}

std::optional<std::string> OptionalText(const Json& value, const char* name) {
    const auto found = value.find(name);
    if (found == value.end() || found->is_null()) return std::nullopt;
    if (!found->is_string()) throw Error("", std::string("环境字段类型无效：") + name);
    return found->get<std::string>();
}

unsigned Fraction(std::uint64_t done, std::uint64_t total, unsigned scale) {
    if (!total) return 0;
    const auto clamped = std::min(done, total);
    return static_cast<unsigned>(static_cast<double>(clamped) * scale / static_cast<double>(total));
}

// ---------------------------------------------------------------- 进度状态

struct ProgressState {
    std::mutex mutex;
    std::optional<fs::path> path;
    std::string phase = "prepare";
    unsigned value = 0;
    std::map<std::string, std::pair<std::uint64_t, unsigned>> components;
    std::string active;
    std::size_t verified = 0, verifyTotal = 0;
    std::string transaction;
    bool persistWarning = false;
};

ProgressState& State() {
    static ProgressState state;
    return state;
}

void Persist(ProgressState& state) {
    if (!state.path) return;
    const auto text = "[progress]\nPhase=" + state.phase + "\nValue=" + std::to_string(state.value) +
        "\nTransaction=" + state.transaction + "\n";
    const auto temporary = fs::path(*state.path).replace_extension("new");
    try {
        WriteFileBytes(temporary, text);
        RetryFile("发布环境进度", *state.path, [&] { ReplaceFileAtomic(temporary, *state.path); });
        state.persistWarning = false;
    } catch (const std::exception& error) {
        // 进度写入失败不能破坏已有环境；安装结果由调用方确认。
        if (!state.persistWarning) {
            std::lock_guard<std::mutex> guard(LineMutex());
            std::cerr << "environment progress publish failed: " << error.what() << std::endl;
            state.persistWarning = true;
        }
    }
}

template <class Change>
void WithState(Change&& change) {
    {
        auto& state = State();
        std::lock_guard<std::mutex> guard(state.mutex);
        change(state);
        Persist(state);
    }
    NotifyTick();
}

void ComponentValue(ProgressState& state, const std::string& id, unsigned value) {
    const auto found = state.components.find(id);
    if (found != state.components.end()) found->second.second = std::max(found->second.second, value);
    double total = 0, done = 0;
    for (const auto& [key, entry] : state.components) {
        total += static_cast<double>(entry.first);
        done += static_cast<double>(entry.first) * entry.second;
    }
    if (total == 0) return;
    const auto percent = static_cast<unsigned>(done / total * progress::PrepareShare / progress::Scale);
    state.value = std::max(state.value, percent);
}

void ComponentChecked(ProgressState& state, const char* phase) {
    state.phase = phase;
    state.verified += 1;
    state.value = progress::PrepareShare +
        Fraction(state.verified, state.verifyTotal, progress::Scale - progress::PrepareShare);
}

}

std::optional<std::string> EnvironmentValue(const char* name) {
#ifdef _WIN32
    std::array<wchar_t, 128> wide{};
    if (!MultiByteToWideChar(CP_UTF8, 0, name, -1, wide.data(), static_cast<int>(wide.size()))) return std::nullopt;
    // 未设置或为空值都按未设置处理。
    const auto length = GetEnvironmentVariableW(wide.data(), nullptr, 0);
    if (!length) return std::nullopt;
    std::wstring value(length, L'\0');
    const auto written = GetEnvironmentVariableW(wide.data(), value.data(), length);
    if (!written) return std::nullopt;
    value.resize(written);
    const auto size = WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return std::nullopt;
    std::string text(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()), text.data(), size, nullptr, nullptr);
    return text;
#else
    const auto* value = std::getenv(name);
    if (!value || !*value) return std::nullopt;
    return std::string(value);
#endif
}

std::vector<std::string> Split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (;;) {
        const auto end = text.find(separator, start);
        parts.push_back(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return parts;
}

std::string LowerAscii(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

void EmitLine(const Json& value) {
    std::function<void(const Json&)> sink;
    {
        auto& hooks = ProgressHooks();
        std::lock_guard<std::mutex> guard(hooks.mutex);
        sink = hooks.lineSink;
    }
    // 行顺序与标准输出保持一致；回调内不得再次写入进度。
    std::lock_guard<std::mutex> guard(LineMutex());
    std::cout << value.dump() << std::endl;
    if (sink) sink(value);
}

void SetProgressLineSink(std::function<void(const Json&)> sink) {
    auto& hooks = ProgressHooks();
    std::lock_guard<std::mutex> guard(hooks.mutex);
    hooks.lineSink = std::move(sink);
}

void SetProgressTick(std::function<void()> tick) {
    auto& hooks = ProgressHooks();
    std::lock_guard<std::mutex> guard(hooks.mutex);
    hooks.tick = std::move(tick);
}

// ---------------------------------------------------------------- 失败

Error::Error(std::string code, const std::string& message, bool retryable, int osError)
    : std::runtime_error(code.empty() ? message : code + ": " + message),
      code(std::move(code)), retryable(retryable), osError(osError) {}

bool Error::TransientFile() const {
#ifdef _WIN32
    // 拒绝访问、共享冲突与锁冲突通常是安全软件或预览程序短暂占用。
    return osError == 5 || osError == 32 || osError == 33;
#else
    return false;
#endif
}

bool Error::PermissionDenied() const {
#ifdef _WIN32
    return osError == 5;
#else
    return osError == 13 || osError == 1;
#endif
}

Error FileFailure(const std::string& action, const fs::path& path, int osError) {
    return Error("FILE", action + "：" + path.u8string() + "（系统错误 " + std::to_string(osError) + "）", false, osError);
}

Error WithContext(const std::string& context, const Error& original) {
    return Error(original.code, context + "：" + original.what(), original.retryable, original.osError);
}

Error NetworkError(const std::string& message) { return Error("NETWORK", message, true); }

int ExitCode(const std::exception& error) {
    const auto* value = dynamic_cast<const Error*>(&error);
    if (value && value->PermissionDenied()) return 31;
    if (!value) return 30;
    if (value->code == "NETWORK") return 20;
    if (value->code == "INTEGRITY") return 21;
    if (value->code == "UNSUPPORTED") return 22;
    if (value->code == "BUSY") return 11;
    if (value->code == "PLAN") return 24;
    return 30;
}

// ---------------------------------------------------------------- 布局

Layout Layout::Resolve() {
    Layout layout;
    const auto override_ = EnvironmentValue("IYW_CLAW_BRAND_HOME");
    layout.root = override_ ? fs::u8path(*override_) : UserHome() / IYW_USER_DIRECTORY;
    if (!layout.root.is_absolute()) throw Error("", "运行环境根目录必须是绝对路径");
    layout.runtime = layout.root / "runtime";
    layout.inventory = layout.root / "inventory";
    layout.staging = layout.root / "staging/environment";
    layout.quarantine = layout.root / "quarantine/environment";
    layout.logs = layout.root / "logs/environment";
    return layout;
}

void Layout::Ensure() const {
    for (const auto& path : {runtime, inventory, staging, quarantine, logs, root / "config", root / "plugins",
             root / "browser/profiles", root / "browser-extensions"}) {
        CreateDirectories(path);
    }
}

fs::path Layout::CurrentSnapshot() const { return inventory / "environment-current.json"; }
fs::path Layout::PendingTransaction() const { return inventory / "pending-environment.txt"; }

fs::path Layout::TransactionDir(const std::string& transaction) const {
    return staging / SafeSegment(transaction, "transaction");
}

fs::path Layout::ComponentDir(const std::string& component, const std::string& version, const std::string& platform) const {
    return runtime / SafeSegment(component, "component") / SafeSegment(version, "version") / SafeSegment(platform, "platform");
}

PlatformIds CurrentPlatformIds() {
    const auto platform = CurrentPlatform();
    // 环境计划沿用助手的架构拼写，32 位为 x86。
    const auto arch = platform.arch == "i686" ? std::string("x86") : platform.arch;
    return {platform.target, arch, platform.target + "-" + arch};
}

std::string SafeSegment(const std::string& value, const char* label) {
    if (value.empty() || value.size() > 128 || value == "." || value == ".." ||
        value.find_first_of("/\\:") != std::string::npos) {
        throw Error("", std::string(label) + " 路径段无效");
    }
    return value;
}

std::string SlashRelative(const fs::path& root, const fs::path& path) {
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        throw Error("", "路径超出受管根目录：" + path.u8string());
    return relative.generic_u8string();
}

fs::path FromSlash(const fs::path& root, const std::string& relative) {
    if (relative.empty()) throw Error("", "受管相对路径无效");
    fs::path result = root;
    for (const auto& part : Split(relative, '/')) {
        if (part.empty() || part == "." || part == "..") throw Error("", "受管相对路径无效");
        result /= fs::u8path(part);
    }
    return result;
}

void RequireSpace(const fs::path& path, std::uint64_t required) {
    std::error_code error;
    const auto space = fs::space(path, error);
    if (error) ThrowFile("读取可用磁盘空间", path, error);
    if (space.available < required) {
        throw Error("", "磁盘空间不足：" + path.u8string() + "；需要 " + std::to_string(required) +
            " 字节，可用 " + std::to_string(space.available) + " 字节");
    }
}

std::string NewUuid(bool simple) {
    std::array<unsigned char, 16> bytes{};
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        throw Error("", "无法生成随机标识");
#else
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    urandom.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!urandom) throw Error("", "无法生成随机标识");
#endif
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0f) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3f) | 0x80);
    static constexpr char Digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(simple ? 32 : 36);
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        if (!simple && (index == 4 || index == 6 || index == 8 || index == 10)) text += '-';
        text += Digits[bytes[index] >> 4];
        text += Digits[bytes[index] & 0x0f];
    }
    return text;
}

std::string NowRfc3339() {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(now - seconds).count();
    const auto raw = std::chrono::system_clock::to_time_t(now);
    std::tm parts{};
#ifdef _WIN32
    gmtime_s(&parts, &raw);
#else
    gmtime_r(&raw, &parts);
#endif
    char buffer[64]{};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%06lld+00:00",
        parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour, parts.tm_min, parts.tm_sec,
        static_cast<long long>(micros));
    return buffer;
}

// ---------------------------------------------------------------- 文件操作

void CreateDirectories(const fs::path& path) {
    std::error_code error;
    fs::create_directories(path, error);
    if (error && error != std::errc::file_exists) ThrowFile("创建目录", path, error);
}

void RemoveAll(const fs::path& path) {
    std::error_code error;
    fs::remove_all(path, error);
    if (error) ThrowFile("删除目录", path, error);
}

void RemoveFile(const fs::path& path) {
    std::error_code error;
    fs::remove(path, error);
    if (error) ThrowFile("删除文件", path, error);
}

void RenamePath(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::rename(from, to, error);
    if (error) ThrowFile("移动路径", from, error);
}

void ReplaceFileAtomic(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        throw FileFailure("替换文件", to, static_cast<int>(GetLastError()));
#else
    RenamePath(from, to);
#endif
}

void CopyFileTo(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, error);
    if (error) ThrowFile("复制文件", from, error);
}

bool PathExists(const fs::path& path) {
    std::error_code error;
    const auto exists = fs::exists(path, error);
    return !error && exists;
}

bool IsDirectory(const fs::path& path) {
    std::error_code error;
    const auto directory = fs::is_directory(path, error);
    return !error && directory;
}

bool IsRegularFile(const fs::path& path) {
    std::error_code error;
    const auto regular = fs::is_regular_file(path, error);
    return !error && regular;
}

std::uint64_t FileSize(const fs::path& path) {
    std::error_code error;
    const auto size = fs::file_size(path, error);
    if (error) ThrowFile("读取文件大小", path, error);
    return static_cast<std::uint64_t>(size);
}

std::string ReadFileBytes(const fs::path& path, std::uint64_t maxBytes) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw FileFailure("读取文件", path, 0);
    std::string text;
    char buffer[16384];
    while (file.read(buffer, sizeof(buffer)) || file.gcount()) {
        text.append(buffer, static_cast<std::size_t>(file.gcount()));
        if (text.size() > maxBytes) throw Error("", "文件超过读取上限：" + path.u8string());
    }
    return text;
}

void WriteFileBytes(const fs::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) throw FileFailure("写入文件", path, 0);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.flush();
    if (!file) throw FileFailure("写入文件", path, 0);
}

void PlainPath(const fs::path& path) {
    std::error_code absoluteError;
    const auto absolute = fs::absolute(path, absoluteError);
    if (absoluteError) ThrowFile("解析环境路径", path, absoluteError);
    fs::path current;
    for (const auto& part : absolute.lexically_normal()) {
        current /= part;
        std::error_code error;
        const auto status = fs::symlink_status(current, error);
        if (error) {
            if (error == std::errc::no_such_file_or_directory) continue;
            ThrowFile("检查环境路径", current, error);
        }
        if (fs::is_symlink(status)) throw Error("", "环境路径包含链接：" + current.u8string());
#ifdef _WIN32
        const auto attributes = GetFileAttributesW(current.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            throw Error("", "环境路径包含联接点：" + current.u8string());
#endif
    }
}

std::string HashFilePath(const fs::path& path) { return HashFile(path); }

bool ValidFile(const fs::path& path, std::uint64_t size, const std::string& sha256) {
    std::error_code error;
    const auto status = fs::status(path, error);
    if (error || !fs::is_regular_file(status)) return false;
    const auto actual = fs::file_size(path, error);
    if (error || static_cast<std::uint64_t>(actual) != size) return false;
    return HashFilePath(path) == sha256;
}

// ---------------------------------------------------------------- 模型序列化

Json ToJson(const InventoryEntry& value) {
    return Json{{"componentKey", value.componentKey}, {"componentKind", value.componentKind},
        {"currentVersion", value.currentVersion}, {"sha256", value.sha256}, {"active", value.active},
        {"pinned", value.pinned}, {"healthy", value.healthy}, {"lkg", value.lkg}};
}

Json ToJson(const FileRecord& value) {
    Json result{{"path", value.path}, {"size", value.size}, {"sha256", value.sha256}};
    if (value.linkTarget) result["linkTarget"] = *value.linkTarget;
    return result;
}

Json ToJson(const InstalledComponent& value) {
    Json files = Json::array();
    for (const auto& record : value.files) files.push_back(ToJson(record));
    return Json{{"minOsVersion", value.minOsVersion}, {"componentId", value.componentId},
        {"componentKind", value.componentKind}, {"optional", value.optional}, {"version", value.version},
        {"versionId", value.versionId}, {"artifactId", value.artifactId}, {"packageKind", value.packageKind},
        {"artifactSha256", value.artifactSha256}, {"relativePath", value.relativePath},
        {"entrypoints", value.entrypoints}, {"files", std::move(files)}};
}

Json ToJson(const EnvironmentSnapshot& value) {
    Json components = Json::array();
    for (const auto& component : value.components) components.push_back(ToJson(component));
    Json result{{"schemaVersion", value.schemaVersion}, {"generation", value.generation},
        {"pcVersion", value.pcVersion}, {"catalogRevision", value.catalogRevision},
        {"bindingRevision", value.bindingRevision}, {"target", value.target}, {"arch", value.arch},
        {"createdAt", value.createdAt}, {"components", std::move(components)}};
    if (value.selectedComponents) result["selectedComponents"] = *value.selectedComponents;
    return result;
}

Json ToJson(const PreparedState& value) {
    Json components = Json::array();
    for (const auto& entry : value.components)
        components.push_back(Json{{"component", ToJson(entry.component)}, {"staged", entry.staged}});
    return Json{{"transactionId", value.transactionId}, {"planId", value.planId},
        {"pcVersion", value.pcVersion}, {"catalogRevision", value.catalogRevision},
        {"bindingRevision", value.bindingRevision}, {"target", value.target}, {"arch", value.arch},
        {"createdAt", value.createdAt}, {"components", std::move(components)}};
}

Json ToJson(const ResolveRequest& value) {
    Json inventory = Json::array();
    for (const auto& entry : value.inventory) inventory.push_back(ToJson(entry));
    Json result{{"schemaVersion", 1}, {"installationId", value.installationId},
        {"clientVersion", value.clientVersion}, {"pcVersion", value.pcVersion}, {"channel", "stable"},
        {"runtime", "desktop"}, {"target", value.target}, {"arch", value.arch}, {"inventory", std::move(inventory)}};
    if (value.osVersion) result["osVersion"] = *value.osVersion;
    return result;
}

EnvironmentArtifact ArtifactFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "环境制品格式无效");
    EnvironmentArtifact artifact;
    artifact.minOsVersion = OptionalStringField(value, "minOsVersion");
    artifact.versionId = StringField(value, "versionId");
    artifact.artifactId = StringField(value, "artifactId");
    artifact.packageKind = StringField(value, "packageKind");
    artifact.fileName = StringField(value, "fileName");
    artifact.size = UnsignedField(value, "size");
    artifact.sha256 = StringField(value, "sha256");
    artifact.url = OptionalStringField(value, "url");
    return artifact;
}

EnvironmentAction ActionFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "环境动作格式无效");
    EnvironmentAction action;
    action.componentId = StringField(value, "componentId");
    action.componentKind = StringField(value, "componentKind");
    action.optional = BoolField(value, "optional");
    action.action = StringField(value, "action");
    action.version = StringField(value, "version");
    action.artifact = ArtifactFromJson(Field(value, "artifact"));
    return action;
}

EnvironmentPlan PlanFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "环境计划格式无效");
    EnvironmentPlan plan;
    plan.planId = StringField(value, "planId");
    plan.pcVersion = StringField(value, "pcVersion");
    plan.target = StringField(value, "target");
    plan.arch = StringField(value, "arch");
    plan.catalogRevision = UnsignedField(value, "catalogRevision");
    plan.bindingRevision = UnsignedField(value, "bindingRevision");
    const auto& actions = Field(value, "actions");
    if (!actions.is_array()) throw Error("", "环境计划动作格式无效");
    for (const auto& item : actions) plan.actions.push_back(ActionFromJson(item));
    return plan;
}

FileRecord FileRecordFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "文件记录格式无效");
    FileRecord record;
    record.path = StringField(value, "path");
    record.size = UnsignedField(value, "size");
    record.sha256 = StringField(value, "sha256");
    record.linkTarget = OptionalText(value, "linkTarget");
    return record;
}

InstalledComponent ComponentFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "组件记录格式无效");
    InstalledComponent component;
    component.minOsVersion = OptionalStringField(value, "minOsVersion");
    component.componentId = StringField(value, "componentId");
    component.componentKind = StringField(value, "componentKind");
    component.optional = BoolField(value, "optional");
    component.version = StringField(value, "version");
    component.versionId = StringField(value, "versionId");
    component.artifactId = StringField(value, "artifactId");
    component.packageKind = StringField(value, "packageKind");
    component.artifactSha256 = StringField(value, "artifactSha256");
    component.relativePath = StringField(value, "relativePath");
    const auto& entrypoints = Field(value, "entrypoints");
    if (!entrypoints.is_object()) throw Error("", "组件入口格式无效");
    for (const auto& entry : entrypoints.items()) {
        if (!entry.value().is_string()) throw Error("", "组件入口格式无效");
        component.entrypoints.emplace(entry.key(), entry.value().get<std::string>());
    }
    const auto& files = Field(value, "files");
    if (!files.is_array()) throw Error("", "组件文件记录格式无效");
    for (const auto& item : files) component.files.push_back(FileRecordFromJson(item));
    return component;
}

EnvironmentSnapshot SnapshotFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "环境清单格式无效");
    EnvironmentSnapshot snapshot;
    snapshot.schemaVersion = static_cast<unsigned>(UnsignedField(value, "schemaVersion"));
    snapshot.generation = StringField(value, "generation");
    snapshot.pcVersion = StringField(value, "pcVersion");
    snapshot.catalogRevision = UnsignedField(value, "catalogRevision");
    snapshot.bindingRevision = UnsignedField(value, "bindingRevision");
    snapshot.target = StringField(value, "target");
    snapshot.arch = StringField(value, "arch");
    snapshot.createdAt = StringField(value, "createdAt");
    const auto selected = value.find("selectedComponents");
    if (selected != value.end() && !selected->is_null()) {
        if (!selected->is_array()) throw Error("", "环境清单选定组件格式无效");
        std::vector<std::string> ids;
        for (const auto& item : *selected) {
            if (!item.is_string()) throw Error("", "环境清单选定组件格式无效");
            ids.push_back(item.get<std::string>());
        }
        snapshot.selectedComponents = std::move(ids);
    }
    const auto& components = Field(value, "components");
    if (!components.is_array()) throw Error("", "环境清单组件格式无效");
    for (const auto& item : components) snapshot.components.push_back(ComponentFromJson(item));
    return snapshot;
}

PreparedState PreparedFromJson(const Json& value) {
    if (!value.is_object()) throw Error("", "准备事务格式无效");
    PreparedState state;
    state.transactionId = StringField(value, "transactionId");
    state.planId = StringField(value, "planId");
    state.pcVersion = StringField(value, "pcVersion");
    state.catalogRevision = UnsignedField(value, "catalogRevision");
    state.bindingRevision = UnsignedField(value, "bindingRevision");
    state.target = StringField(value, "target");
    state.arch = StringField(value, "arch");
    state.createdAt = StringField(value, "createdAt");
    const auto& components = Field(value, "components");
    if (!components.is_array()) throw Error("", "准备事务组件格式无效");
    for (const auto& item : components) {
        if (!item.is_object()) throw Error("", "准备事务组件格式无效");
        PreparedComponent entry;
        entry.component = ComponentFromJson(Field(item, "component"));
        entry.staged = BoolField(item, "staged");
        state.components.push_back(std::move(entry));
    }
    return state;
}

// ---------------------------------------------------------------- 进度

namespace progress {

void Configure(const std::optional<fs::path>& path) {
    if (path && !path->is_absolute()) throw Error("", "进度文件必须是绝对路径");
    auto& state = State();
    std::lock_guard<std::mutex> guard(state.mutex);
    state.path = path;
    state.phase = "prepare";
    state.value = 0;
    state.components.clear();
    state.active.clear();
    state.verified = 0;
    state.verifyTotal = 0;
    state.transaction.clear();
    state.persistWarning = false;
    Persist(state);
}

void Plan(const std::vector<EnvironmentAction>& actions) {
    WithState([&](ProgressState& state) {
        state.components.clear();
        for (const auto& action : actions)
            state.components[action.componentId] = {std::max<std::uint64_t>(action.artifact.size, 1), 0};
    });
}

void Phase(const char* value) {
    WithState([&](ProgressState& state) { state.phase = value; });
}

std::optional<unsigned> Percent() {
    auto& state = State();
    std::lock_guard<std::mutex> guard(state.mutex);
    return state.value / (Scale / 100);
}

void Event(const std::string& component, const std::string& phase, std::uint64_t done, std::uint64_t total) {
    WithState([&](ProgressState& state) {
        if (phase == "checking") {
            state.phase = "checking";
        } else if (phase == "revalidating") {
            state.phase = "revalidating";
        } else if (phase == "verifying") {
            state.phase = "verifying";
        } else if (phase == "reuse-checking") {
            state.phase = "reusing";
        } else if (phase == "downloading") {
            state.phase = "downloading";
            ComponentValue(state, component, Fraction(done, total, DownloadShare));
        } else if (phase == "downloaded" || phase == "cached") {
            state.phase = "downloaded";
            ComponentValue(state, component, DownloadShare);
        } else if (phase == "extracting") {
            state.phase = "extracting";
            state.active = component;
            ComponentValue(state, component, DownloadShare);
        } else if (phase == "reused" || phase == "component-prepared" || phase == "optional-skipped") {
            state.phase = "preparing";
            ComponentValue(state, component, Scale);
        } else if (phase == "verified") {
            ComponentChecked(state, "verifying");
        } else if (phase == "reuse-checked") {
            ComponentChecked(state, "reusing");
        } else if (phase == "committed") {
            state.phase = "committed";
            state.value = Scale;
        }
    });
}

void Extracted(std::uint64_t done, std::uint64_t total) {
    WithState([&](ProgressState& state) {
        state.phase = "extracting";
        const auto active = state.active;
        ComponentValue(state, active, DownloadShare + Fraction(done, total, ExtractionShare));
    });
}

void Prepared(const std::string& transaction) {
    WithState([&](ProgressState& state) {
        state.phase = "prepared";
        state.transaction = transaction;
        state.value = PrepareShare;
    });
}

void Committing(std::size_t count) {
    WithState([&](ProgressState& state) {
        state.phase = "commit";
        state.value = PrepareShare;
        state.verifyTotal = count;
    });
}

void Heartbeat() { NotifyTick(); }

}

}
