#pragma once
#include "installer.h"
#include <functional>
#include <stdexcept>

namespace setup {
inline constexpr char FusionBase[] = "https://gateway.iyw.cn/iyw-fusion-api";
using Receive = std::function<void(const char*, std::size_t)>;
// 服务返回了非预期状态码；body 保留错误响应正文，供环境计划区分可重试与永久失败。
struct HttpStatusError : std::runtime_error {
    unsigned status = 0;
    std::string body;
    HttpStatusError(unsigned status, std::string body);
};
// 只允许已登记的 HTTPS 下载域名；环境制品与安装包共用同一白名单。
void ValidateDownloadURL(const std::string& url);
inline bool IsOptionalPreset(const std::string& id) {
    return id == "chromix" || id == "agent-browser" || id == "officecli" ||
        id == "agent-reach" || id == "cua-driver";
}
Platform CurrentPlatform();
std::string CurrentOSVersion();
void RequireMacOS(const std::string& minimum);
void RequireNodeOS(const std::string& version);
fs::path DefaultInstallRoot();
fs::path CreateStaging();
Release ParseRelease(const std::string& body);
bool ValidateRequestedRelease(const Release& release, std::string& error);
Release ResolveRelease(const Platform& platform, InstallJob& job);
void RequireBrandRuntime(const fs::path& executable);
Release ResolveCandidate(const Platform& platform, InstallJob& job);
Release ResolveChannelRelease(const Platform& platform, InstallJob& job,const std::string& channel);
Release ResolveStableRelease(const Platform& platform, InstallJob& job);
fs::path BrandConfigurationDirectory(const fs::path& root);
fs::path InstalledBrandIcon(const fs::path& root);
void PrepareBrandAssets(const fs::path& root);
void SaveBrandConfiguration(FileWork& work);
void ReadHttps(const std::string& url, const Receive& receive, InstallJob& job);
void PostHttps(const std::string& url,const std::string& body,const Receive& receive,InstallJob& job);
bool ReadHttpsRange(const std::string& url, const std::pair<std::uint64_t,std::uint64_t>& range,
    const Receive& receive, InstallJob& job);
void DownloadPackage(const Release& release, FileWork& work);
struct PackageDigestMismatch : std::runtime_error { using std::runtime_error::runtime_error; };
fs::path ApplicationCacheDirectory();
void PreparePackage(const Release& release, FileWork& work, const UpdateRequest* request);
void VerifyDownload(const Release& release, FileWork& work);
void InstallPackage(const Release& release, FileWork& work);
void VerifyInstalled(const Release& release, FileWork& work);
// 把当前向导保存为常驻副本，返回应用侧登记的绝对路径。
fs::path InstallUnifiedInstaller(const fs::path& root);
void LaunchInstalled(const Snapshot& state, bool restoreSession = false);
void LaunchExistingForUpdate(const fs::path& root);
void CheckSystem(FileWork& work);
fs::path UserHome();
void CheckEnvironment(FileWork& work);
void ResolvePresetEnvironment(const Release& release,FileWork& work);
bool ReuseApplication(const Release& release,FileWork& work);
std::vector<std::string> MissingPresetComponents(const FileWork& work);
void PrefetchEnvironment(FileWork& work);
std::string HashFile(const fs::path& path);
void PrepareEnvironment(const Release& release, FileWork& work, bool preparedByInstaller);
// 进程内执行环境事务：进度行写入 work.progress.logPath，状态变化时刷新向导界面。
// 返回值写入 result，失败原因写入 error。
bool RunEnvironment(FileWork& work, const std::function<std::string()>& operation, std::string& result,
    std::string& error);
void FinishDeployment(FileWork& work, bool success);
}
