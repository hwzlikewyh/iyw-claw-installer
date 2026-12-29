#pragma once
#include "payload.h"
#include "windows_support.h"
#include <stdexcept>

namespace setup {
inline void RemoveOwnedTree(const fs::path& path) {
    RequirePlainPath(path);
    if(!fs::exists(path))return;
    for(const auto& entry:fs::recursive_directory_iterator(path))RequirePlainPath(entry.path());
    fs::remove_all(path);
}

inline void DiscardUncommittedPayload(FileWork& work) {
    // 退出超时或取消发生在写事务前，仅回收本次创建的解包目录。
    if(work.installerStarted||fs::exists(work.deployment/"selection.json"))return;
    const auto expected=work.progress.destination/"staging"/("direct-"+work.staging.filename().u8string());
    if(work.deployment!=expected)return;
    try {
        RemoveOwnedTree(expected/"incoming");
        if(fs::is_empty(expected))fs::remove(expected);
    } catch(const std::exception&) {
        work.progress.events.push_back("暂时无法回收本次解包文件，已保留在暂存目录。");
    }
}

inline bool DirectoryBusy(DWORD error) {
    return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION ||
        error == ERROR_LOCK_VIOLATION;
}

inline DWORD AppDirectoryDeleteAccess(const fs::path& directory) {
    // 改名需要 DELETE 权限；目录中可创建文件并不能证明目录本身可改名。
    Handle handle(CreateFileW(directory.c_str(), DELETE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    return handle.get() == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
}

inline DWORD TryMoveAppDirectory(const fs::path& from, const fs::path& to, FileWork* work = nullptr) {
    // 同卷改名是提交边界，禁止覆盖目标或跨卷复制。
    constexpr DWORD RetryDelayMs = 250;
    constexpr unsigned Attempts = 121;
    for (unsigned attempt = 1; ; ++attempt) {
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) {
            if (work && attempt > 1)
                work->progress.events.push_back("应用目录已释放，切换成功，尝试次数：" + std::to_string(attempt));
            return ERROR_SUCCESS;
        }
        const auto error = GetLastError();
        const auto access = DirectoryBusy(error) ? AppDirectoryDeleteAccess(from) : ERROR_SUCCESS;
        if (work && attempt == 1) {
            work->progress.detail = "等待 Windows 释放应用目录";
            work->progress.events.push_back(work->progress.detail + "，win32_error=" + std::to_string(error) +
                "，delete_access_error=" + std::to_string(access));
        }
        if (error == ERROR_ACCESS_DENIED && access == ERROR_ACCESS_DENIED) return error;
        if (!DirectoryBusy(error) || attempt == Attempts) {
            if (work)
                work->progress.events.push_back("目录切换未完成，尝试次数：" + std::to_string(attempt) +
                    "，win32_error=" + std::to_string(error));
            return error;
        }
        if (work) Advance(*work, 0);
        Sleep(RetryDelayMs);
    }
}

inline std::string DirectoryMoveFailure(const fs::path& from, const fs::path& to, DWORD error) {
    return "应用目录切换失败，win32_error=" + std::to_string(error) +
        "，从 " + from.u8string() + " 到 " + to.u8string();
}

inline void MoveAppDirectory(const fs::path& from, const fs::path& to, FileWork* work = nullptr) {
    const auto error = TryMoveAppDirectory(from, to, work);
    if (error != ERROR_SUCCESS) {
        const auto access = AppDirectoryDeleteAccess(from);
        throw std::runtime_error(DirectoryMoveFailure(from, to, error) +
            "，delete_access_error=" + std::to_string(access));
    }
}

inline void ActivatePreparedApp(const Release& release, FileWork& work) {
    const auto source = work.deployment / "incoming/app";
    const auto target = work.progress.destination / "app";
    const auto error = TryMoveAppDirectory(source, target, &work);
    if (error == ERROR_SUCCESS) return;
    const auto reason = DirectoryMoveFailure(source, target, error);
    if (!DirectoryBusy(error) || fs::exists(target)) throw std::runtime_error(reason);

    // 原暂存文件可能仍被扫描或独占。直接从已锁定并验签的安装包重新展开，
    // 确保整个候选目录校验通过之后才对外可见。
    work.progress.events.push_back(reason);
    work.progress.detail = "正在从本地安装包重新准备应用";
    work.progress.events.push_back(work.progress.detail);
    work.job.Publish(work.progress);
    const auto candidate = work.deployment / "replacement";
    ExtractPayload(work, candidate);
    ValidatePayloadTree(candidate, release, work);
    MoveAppDirectory(candidate / "app", target, &work);
}
}
