#include "payload.h"
#include "windows_support.h"
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace setup {
namespace {
constexpr std::uint64_t MaxPackageSize = 1024 * MiB;
constexpr char Filename[] = "iyw-claw_" IYW_GPUI_VERSION "_x64-app-payload.zip";
const auto Tag = "test-" IYW_GPUI_VERSION "-gpui-" + std::string(IYW_GPUI_SOURCE, 12);
const auto PackageURL = "https://github.com/hwzlikewyh/iyw-claw/releases/download/" + Tag + "/" + Filename;

void RequirePlatform(const Platform& platform) {
    if (platform.target != "windows" || platform.arch != "x86_64")
        throw std::runtime_error("此 GPUI 安装包需要 Windows x64。");
}

#if __has_include("gpui-payload.generated.h")
// 已发布的应用包可在构建向导时固定完整元数据，用户端只需取得实际缺少的文件。
#include "gpui-payload.generated.h"
Release PinnedPackage(const std::string& url) {
    return {IYW_GPUI_VERSION, url, PinnedDigest, PinnedSize, PinnedSignature, PayloadKind, {}, "beta"};
}
Release ReadRelease(InstallJob& job) {
    CheckCancel(job);
    return PinnedPackage(PackageURL);
}
#else
constexpr std::uint64_t MaxSignatureSize = 32768;
const auto ReleaseURL = "https://api.github.com/repos/hwzlikewyh/iyw-claw/releases/tags/" + Tag;

std::string ReadMetadata(const std::string& url, std::uint64_t limit, InstallJob& job) {
    std::string result;
    ReadHttps(url, [&](const char* bytes, std::size_t count) {
        if (result.size() + count > limit) throw std::runtime_error("GPUI 发布信息超过大小限制。");
        result.append(bytes, count);
    }, job);
    return result;
}

const nlohmann::json& PublishedAsset(const nlohmann::json& assets, const std::string& suffix) {
    for (const auto& item : assets) {
        if (item.at("name") == Filename + suffix && item.at("state") == "uploaded" &&
            item.at("browser_download_url") == PackageURL + suffix && item.at("size").is_number_unsigned())
            return item;
    }
    throw std::runtime_error("GPUI 测试版缺少对应的 Windows 应用包或发布签名。");
}

Release ReadRelease(InstallJob& job) {
    const auto info = nlohmann::json::parse(ReadMetadata(ReleaseURL, MiB, job));
    if (info.at("draft") != false || info.at("prerelease") != true || info.at("tag_name") != Tag ||
        info.at("target_commitish") != IYW_GPUI_SOURCE || !info.at("assets").is_array())
        throw std::runtime_error("GPUI 测试版与安装向导的构建来源不一致。");
    const auto& package = PublishedAsset(info.at("assets"), "");
    const auto size = package.at("size").get<std::uint64_t>();
    const auto digest = package.at("digest").get<std::string>();
    constexpr std::string_view prefix = "sha256:";
    constexpr std::size_t digestLength = 64;
    if (!size || size > MaxPackageSize || digest.rfind(prefix, 0) != 0 || digest.size() != prefix.size() + digestLength ||
        digest.find_first_not_of("0123456789abcdef", prefix.size()) != std::string::npos)
        throw std::runtime_error("GPUI 应用包大小或发布摘要无效。");
    const auto length = PublishedAsset(info.at("assets"), ".sig").at("size").get<std::uint64_t>();
    if (!length || length > MaxSignatureSize) throw std::runtime_error("GPUI 发布签名长度无效。");
    const auto signature = ReadMetadata(PackageURL + ".sig", length, job);
    if (signature.size() != length) throw std::runtime_error("GPUI 发布签名下载不完整。");
    return {IYW_GPUI_VERSION, PackageURL, digest.substr(prefix.size()), size, signature, PayloadKind, {}, "beta"};
}
#endif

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

bool HasLocalGpuiPackage() {
    const auto package = CurrentInstaller().parent_path() / Filename;
#if __has_include("gpui-payload.generated.h")
    return fs::exists(package);
#else
    return fs::exists(package) && fs::exists(package.wstring() + L".sig");
#endif
}

bool IsGpuiDownload(const std::string& url) {
#if __has_include("gpui-payload.generated.h")
    return url == PackageURL;
#else
    return url == ReleaseURL || url == PackageURL || url == PackageURL + ".sig";
#endif
}

bool IsGpuiPackage(const Release& release) {
    return release.url.empty() || release.url == PackageURL;
}

Release ResolveGpuiRelease(const Platform& platform, InstallJob& job) {
    RequirePlatform(platform);
    try {
        return ReadRelease(job);
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error("GPUI 测试版发布信息格式无效，请重试或使用完整安装包。");
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("无法获取 GPUI 测试版，请重试或使用完整安装包。") + error.what());
    }
}

UpdateRequest GpuiPackage(const fs::path& destination) {
    RequirePlatform(CurrentPlatform());
    const auto package = CurrentInstaller().parent_path() / Filename;
    const auto size = PackageFileSize(package, MaxPackageSize);
    UpdateRequest request;
    request.destination = destination;
    request.packageCache = package;
    request.resumedFresh = true;
#if __has_include("gpui-payload.generated.h")
    if (size != PinnedSize) throw std::runtime_error("向导同目录的 GPUI 应用包大小不符，请重新下载完整安装包。");
    request.release = PinnedPackage({});
#else
    const auto signature = fs::path(package.wstring() + L".sig");
    const auto length = PackageFileSize(signature, MaxSignatureSize);
    std::string text(static_cast<std::size_t>(length), '\0');
    std::ifstream stream(signature, std::ios::binary);
    if (!stream.read(text.data(), static_cast<std::streamsize>(length)))
        throw std::runtime_error("读取 GPUI 发布签名失败。");
    // 暂存时复核摘要，发布签名和载荷内的源提交由原安装事务校验。
    request.release = {IYW_GPUI_VERSION, {}, HashFile(package), size, text, PayloadKind, {}, "beta"};
#endif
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
