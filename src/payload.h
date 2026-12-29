#pragma once
#include "release.h"
#include <nlohmann/json.hpp>
namespace setup {
inline constexpr char PayloadKind[] = "app_payload_zip";
inline constexpr char LegacyPendingMarker[] = "staging/installer-app-pending-v1";
inline constexpr std::uint64_t MaxPayloadBytes = 4ULL * 1024 * MiB;
inline constexpr unsigned MaxPayloadFiles = 100000;
void VerifyPayload(const Release& release, FileWork& work);
#ifdef IYW_GPUI_SOURCE
bool HasLocalGpuiPackage();
Release ResolveGpuiRelease(const Platform& platform, InstallJob& job);
bool IsGpuiPackage(const Release& release);
UpdateRequest GpuiPackage(const fs::path& destination);
void VerifyGpuiPackage();
#endif
fs::path PayloadRelative(const std::string& value);
void RequirePlainPath(const fs::path& path);
void ExtractPayload(FileWork& work, const fs::path& root);
void ValidatePayloadTree(const fs::path& root, const Release& release, FileWork& work);
void BeginDirectInstall(const Release& release, FileWork& work);
void PrepareDirectPayload(const Release& release, FileWork& work);
void FinishDirectInstall(FileWork& work, bool success);
void PrepareDirectEnvironment(const Release& release, FileWork& work, bool beforeExit = false);
void RegisterDirectInstall(const Release& release, FileWork& work);
void StopInstalledProcesses(FileWork& work);
void EnsureWebView(FileWork& work);
void RecoverDirectInstall(FileWork& work);
void PrepareDirectUninstall(FileWork& work);
void LockDirectInstall(FileWork& work);
void WriteDeploymentSelection(const Release& release, FileWork& work, bool reused);
void PollEnvironmentProgress(FileWork& work);
bool DirectNeedsElevation(const fs::path& root);
void InstallDirectElevated(const Release& release, FileWork& work, const UpdateRequest* request);
int RunElevatedInstall(const fs::path& request, unsigned parentPid);
void UninstallDirectElevated(const fs::path& root);
void SaveDeployment(FileWork& work, const std::string& state);
void WriteDurableJSON(const fs::path& path, const nlohmann::json& value);
fs::path CurrentInstaller();
void UninstallDirect(const fs::path& root);
void AwaitUpdateParent(const UpdateRequest& request);
void ReportUpdateFailure(const UpdateRequest& request, const std::string& detail);
void RestoreDirectRegistration(FileWork& work);
}
