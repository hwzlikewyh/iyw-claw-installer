#include "env.h"
#include <initializer_list>
#include <iostream>
#include <vector>

namespace setup::env {

const char BasicGitProfileFile[] = "git-basic-profile.txt";
const char BasicGitEntrypoint[] = "git-basic";

#ifdef __APPLE__
namespace {

// 只有已核验的归档可以转换为基础模式；其他版本不推断兼容。
constexpr char AuditedVersion[] = "2.53.0+dugite.4";
constexpr const char* AuditedDigests[] = {
    "ae6686718aa34f4140424db16b92a47dcffd6d1f312eb8b5f3b267f7404e2680",
    "f9dc64635a5b62fbd7ad95db73268bbb8912255ac516d65d37bf7af22fcb8ffe",
};
constexpr const char* UnsupportedHelpers[] = {"git-lfs", "git-credential-manager", "git-credential-manager-core"};
constexpr const char* UnsupportedRuntimes[] = {
    "libcoreclr.dylib", "libclrgc.dylib", "libclrgcexp.dylib", "libclrjit.dylib", "libmscordaccore.dylib",
    "libmscordbi.dylib", "libhostfxr.dylib", "libhostpolicy.dylib",
};
// 旧系统不提供 LFS 与内置凭据管理器：入口保留，但明确失败。
constexpr char Shim[] = "#!/bin/sh\nprintf '%s\\n' '当前 macOS 仅提供基础 Git；Git LFS 和内置凭据管理器需要 macOS 12 或更高版本。' >&2\nexit 1\n";

bool StartsWith(const std::string& value, const std::string& prefix) {
    return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool UnsupportedFile(const std::string& name) {
    for (const auto* helper : UnsupportedHelpers) {
        if (name == helper) return true;
    }
    if (name == "createdump") return true;
    for (const auto* suffix : {".dll", ".pdb", ".deps.json", ".runtimeconfig.json"}) {
        if (EndsWith(name, suffix)) return true;
    }
    if (StartsWith(name, "libSystem.") && EndsWith(name, ".dylib")) return true;
    for (const auto* runtime : UnsupportedRuntimes) {
        if (name == runtime) return true;
    }
    return false;
}

void RequireAudited(const EnvironmentAction& action) {
    const bool known = action.artifact.sha256 == AuditedDigests[0] || action.artifact.sha256 == AuditedDigests[1];
    if (action.version != AuditedVersion || !known)
        throw Error("", "此 Git 归档尚未验证可在 macOS 11 提供基础功能");
}

// 不跟随链接；先收集再删除，避免遍历过程中改动目录。
void RemoveExtensions(const fs::path& directory) {
    std::vector<fs::path> stale, directories{directory};
    for (std::size_t index = 0; index < directories.size(); ++index) {
        std::error_code error;
        fs::directory_iterator iterator(directories[index], error);
        if (error) throw FileFailure("读取 Git 暂存目录失败", directories[index], error.value());
        std::vector<fs::path> children;
        for (; iterator != fs::directory_iterator(); iterator.increment(error)) {
            if (error) throw FileFailure("读取 Git 暂存目录失败", directories[index], error.value());
            const auto path = iterator->path();
            std::error_code statusError;
            const auto status = iterator->symlink_status(statusError);
            if (statusError) throw FileFailure("读取 Git 暂存目录失败", path, statusError.value());
            if (fs::is_directory(status) && !fs::is_symlink(status)) {
                children.push_back(path);
                continue;
            }
            if ((fs::is_regular_file(status) || fs::is_symlink(status)) && UnsupportedFile(path.filename().u8string()))
                stale.push_back(path);
        }
        directories.insert(directories.end(), children.begin(), children.end());
    }
    for (const auto& path : stale) {
        RetryFile("移除不兼容的 Git 附加运行文件", path, [&] { RemoveFile(path); });
    }
}

void WriteShims(const fs::path& directory) {
    for (const auto* helper : UnsupportedHelpers) {
        const auto path = directory / helper;
        RetryFile("写入 Git 不支持功能的提示入口", path, [&] { WriteFileBytes(path, Shim); });
        std::error_code error;
        fs::permissions(path, fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
            fs::perms::others_read | fs::perms::others_exec, error);
        if (error) throw FileFailure("设置 Git 提示入口权限", path, error.value());
    }
}

}
#endif

void PrepareBasicGit(const EnvironmentAction& action, const fs::path& root) {
#ifdef __APPLE__
    if (action.componentId != "git" || !BasicGitOnly()) return;
    RequireAudited(action);
    const auto directory = root / "libexec/git-core";
    std::error_code error;
    const auto status = fs::symlink_status(directory, error);
    if (error) throw FileFailure("读取 Git 暂存目录", directory, error.value());
    if (!IsRegularFile(root / "bin/git") || fs::is_symlink(status) || !fs::is_directory(status))
        throw Error("", "macOS 基础 Git 归档布局无效");
    RemoveExtensions(directory);
    WriteShims(directory);
    const auto profile = root / BasicGitProfileFile;
    RetryFile("写入 Git 基础模式标记", profile, [&] { WriteFileBytes(profile, "macos-basic-git-v1\n"); });
    std::cerr << "environment Git: macOS basic mode prepared; LFS and bundled credential manager disabled" << std::endl;
#else
    (void)action;
    (void)root;
#endif
}

}
