#include "payload.h"
#include "windows_support.h"
#include <fstream>
#include <stdexcept>

namespace setup {
namespace {
constexpr std::uint64_t MaxPackageSize = 1024 * MiB;
constexpr std::uint64_t MaxSignatureSize = 32768;

std::uint64_t PackageFileSize(const fs::path& path, std::uint64_t limit) {
    RequirePlainPath(path);
    if (!fs::is_regular_file(path))
        throw std::runtime_error("请完整解压 GPUI 安装包，保留向导同目录的应用包和签名文件。");
    const auto size = fs::file_size(path);
    if (!size || size > limit) throw std::runtime_error("GPUI 安装文件大小无效。");
    return size;
}

struct VerificationDirectory {
    fs::path path = CreateStaging();
    ~VerificationDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};
}

UpdateRequest GpuiPackage(const fs::path& destination) {
    const auto platform = CurrentPlatform();
    if (platform.target != "windows" || platform.arch != "x86_64")
        throw std::runtime_error("此 GPUI 安装包需要 Windows x64。");
    const auto directory = CurrentInstaller().parent_path();
    const auto package = directory / "iyw-claw_" IYW_GPUI_VERSION "_x64-app-payload.zip";
    const auto signature = fs::path(package.wstring() + L".sig");
    const auto size = PackageFileSize(package, MaxPackageSize);
    const auto length = PackageFileSize(signature, MaxSignatureSize);
    std::string text(static_cast<std::size_t>(length), '\0');
    std::ifstream stream(signature, std::ios::binary);
    if (!stream.read(text.data(), static_cast<std::streamsize>(length)))
        throw std::runtime_error("读取 GPUI 发布签名失败。");
    UpdateRequest request;
    request.destination = destination;
    request.packageCache = package;
    request.resumedFresh = true;
    // 暂存时复核摘要，发布签名和载荷内的源提交由原安装事务校验。
    request.release = {IYW_GPUI_VERSION, {}, HashFile(package), size, text, PayloadKind};
    return request;
}

void VerifyGpuiPackage() {
    VerifySignature(CurrentInstaller());
    VerificationDirectory directory;
    const auto request = GpuiPackage(directory.path);
    InstallJob job;
    Snapshot progress;
    FileWork work{job, directory.path, progress, std::chrono::steady_clock::now(), {}};
    fs::copy_file(request.packageCache, directory.path / "setup.exe");
    VerifyDownload(request.release, work);
    const auto root = directory.path / "app-payload";
    ExtractPayload(work, root);
    ValidatePayloadTree(root, request.release, work);
}
}
