#pragma once
#include "payload.h"
#include "windows_support.h"
#include <algorithm>
#include <fstream>

namespace setup::gpui {
using Clock = std::chrono::steady_clock;
constexpr auto DownloadBudget = std::chrono::minutes(15);
constexpr auto PublishInterval = std::chrono::milliseconds(100);
constexpr auto ResumeBlock = 8 * MiB;
constexpr std::uint64_t MinimumProgress = 64 * 1024;
constexpr unsigned MaxStalls = 3;

// 断点只保存连续前缀。它不属于已验签的 .package 缓存，完成后仍走完整的 VerifyDownload。
inline fs::path PartialPath(const Release& release, FileWork& work) {
    try {
        const auto path = ApplicationCacheDirectory() / (release.sha256 + ".gpui-part");
        RequirePlainPath(path);
        return path;
    } catch (const std::exception&) {
        work.progress.events.push_back("无法访问续传缓存，本次仅在向导运行期间续传。");
        return {};
    }
}

inline void RestorePrefix(const fs::path& cache, FileWork& work) {
    std::error_code error;
    if (cache.empty() || !fs::is_regular_file(fs::symlink_status(cache, error))) return;
    const auto size = fs::file_size(cache, error);
    if (error || !size || size >= work.progress.phaseTotal) return;
    const auto part = work.staging / "setup.part";
    if (!fs::copy_file(cache, part, error) || fs::file_size(part, error) != size) return;
    work.progress.phaseDone = size;
    work.progress.events.push_back("已恢复 GPUI 应用包下载进度，字节数 " + std::to_string(size));
}

inline void SavePrefix(const fs::path& cache, FileWork& work) {
    const auto done = work.progress.phaseDone;
    if (cache.empty() || !done || done >= work.progress.phaseTotal) return;
    try {
        const auto part = work.staging / "setup.part";
        RequirePlainPath(cache);
        fs::create_directories(cache.parent_path());
        if (fs::file_size(part) != done) throw std::runtime_error("临时文件大小不符。");
        if (!MoveFileExW(part.c_str(), cache.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
            const auto code = GetLastError();
            work.progress.events.push_back("未能保存本次下载进度，系统错误：" + std::to_string(code));
            return;
        }
        work.progress.events.push_back("已保存下载进度，重试时可续传。字节数 " + std::to_string(done));
    } catch (const std::exception&) {
        work.progress.events.push_back("无法复核续传缓存或临时文件，未能保存本次下载进度。");
    }
}

struct Transfer {
    const Release& release;
    FileWork& work;
    std::ofstream& file;
    Clock::time_point started = Clock::now();
    Clock::time_point lastPublish = started;
    bool supportsRange = true;

    void CheckTime() const {
        CheckCancel(work.job);
        if (Clock::now() - started >= DownloadBudget)
            throw DownloadInterrupted("本次下载已用时 " + std::to_string(DownloadBudget.count()) + " 分钟。");
    }

    void Write(const char* bytes, std::size_t count, std::uint64_t limit) {
        CheckTime();
        auto& done = work.progress.phaseDone;
        if (count > limit - done) throw std::runtime_error("下载大小超过请求范围。");
        file.write(bytes, static_cast<std::streamsize>(count));
        if (!file) throw std::runtime_error("写入安装包失败。");
        done += count;
        const auto now = Clock::now();
        if (now - lastPublish >= PublishInterval || done == release.size) {
            lastPublish = now;
            Advance(work, 0);
        }
    }

    void ReadFull() {
        // 代理忽略 Range 时仅回退一次。略过已写入的前缀，避免把完整响应追加到断点。
        auto skip = work.progress.phaseDone;
        ReadHttps(release.url, [&](const char* bytes, std::size_t count) {
            const auto ignored = static_cast<std::size_t>(std::min<std::uint64_t>(skip, count));
            skip -= ignored;
            Write(bytes + ignored, count - ignored, release.size);
        }, work.job);
    }

    void Fetch(bool resume) {
        const auto offset = work.progress.phaseDone;
        auto limit = release.size;
        if (resume) {
            limit = std::min(release.size, offset + ResumeBlock);
            supportsRange = ReadHttpsRange(release.url, {offset, limit - 1}, [&](const char* bytes, std::size_t count) {
                Write(bytes, count, limit);
            }, work.job);
        }
        if (!supportsRange) {
            work.progress.events.push_back("服务器忽略了分段请求，尝试一次完整下载。");
            CheckTime();
            limit = release.size;
        }
        if (!resume || !supportsRange) ReadFull();
        if (work.progress.phaseDone != limit) throw DownloadInterrupted("连接提前结束。");
    }

    void Retry(const DownloadInterrupted& error, unsigned stalls) {
        const auto done = work.progress.phaseDone;
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - started);
        work.progress.events.push_back("下载 " + std::to_string(elapsed.count()) + " 秒，已收到 " +
            std::to_string(done) + "/" + std::to_string(release.size) + " 字节。" + error.what());
        if (!supportsRange || stalls >= MaxStalls || elapsed >= DownloadBudget) throw error;
        work.progress.detail = done ? "正在续传应用包" : "正在重新连接下载服务";
        Advance(work, 0);
        for (unsigned second = 0; second < stalls; ++second) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            CheckTime();
        }
    }

    void Run() {
        unsigned stalls = 0;
        bool resume = work.progress.phaseDone != 0;
        while (work.progress.phaseDone < release.size) {
            CheckTime();
            const auto before = work.progress.phaseDone;
            try {
                Fetch(resume);
                stalls = 0;
            } catch (const DownloadInterrupted& error) {
                CheckCancel(work.job);
                const auto done = work.progress.phaseDone;
                if (done == release.size) break;
                // 防止每次仅返回几个字节的代理反复重置重试次数。
                stalls = done - before < MinimumProgress ? stalls + 1 : 0;
                Retry(error, stalls);
                resume = true;
            }
        }
    }
};

inline void Download(const Release& release, FileWork& work) {
    const auto cache = PartialPath(release, work);
    RestorePrefix(cache, work);
    const bool resumed = work.progress.phaseDone != 0;
    if (resumed) work.progress.detail = "正在续传应用包";
    const auto mode = resumed ? std::ios::app : std::ios::trunc;
    std::ofstream file(work.staging / "setup.part", std::ios::binary | mode);
    if (!file) throw std::runtime_error("无法创建下载缓存。");
    Advance(work, 0);
    try {
        Transfer{release, work, file}.Run();
    } catch (const DownloadInterrupted& error) {
        file.close();
        if (!file) throw std::runtime_error("写入安装包失败。");
        SavePrefix(cache, work);
        throw std::runtime_error(std::string("GPUI 应用包下载中断。") + error.what());
    }
    file.close();
    if (!file) throw std::runtime_error("写入安装包失败。");
    std::error_code ignored;
    if (resumed) fs::remove(cache, ignored);
}
}
