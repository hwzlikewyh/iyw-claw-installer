#include "env.h"
#include "release.h"
#include <chrono>
#include <fstream>
#include <utility>

namespace setup::env {
namespace {

constexpr std::uint64_t MaxPlanBytes = 8 * MiB;
constexpr std::uint64_t MaxErrorBodyBytes = 64 * 1024;

std::string FusionBaseUrl() {
    const auto override_ = EnvironmentValue("IYW_CLAW_FUSION_API_BASE_URL");
    auto base = override_ ? *override_ : std::string(FusionBase);
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

std::string HostOf(const std::string& url) {
    const auto scheme = url.find("://");
    const auto start = scheme == std::string::npos ? 0 : scheme + 3;
    const auto end = url.find_first_of("/?#", start);
    auto authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const auto colon = authority.find(':');
    if (colon != std::string::npos) authority = authority.substr(0, colon);
    return authority;
}

void ValidateArtifactUrls(const EnvironmentPlan& plan, const std::string& base) {
    const auto fusionHost = HostOf(base);
    for (const auto& action : plan.actions) {
        if (action.action == "keep") continue;
        const auto& url = action.artifact.url;
        if (url.rfind("https://", 0) != 0) throw Error("", "环境制品必须使用 HTTPS 直链地址");
        const auto authority = url.substr(8, url.find_first_of("/?#", 8) - 8);
        const auto host = HostOf(url);
        if (authority.empty() || host.empty()) throw Error("", "环境制品下载地址缺少主机");
        if (authority.find('@') != std::string::npos) throw Error("", "环境制品下载地址不允许携带凭据");
        if (url.find('#') != std::string::npos) throw Error("", "环境制品下载地址不允许包含片段");
        if (host == fusionHost) throw Error("", "环境制品必须使用对象存储直链，不能指向 Fusion 服务");
        ValidateDownloadURL(url);
    }
}

EnvironmentPlan ResolveOnce(const ResolveRequest& request) {
    const auto base = FusionBaseUrl();
    const auto url = base + "/app-updates/v1/environment/resolve";
    std::string response;
    unsigned status = 200;
    InstallJob job;
    try {
        PostHttps(url, ToJson(request).dump(), [&](const char* bytes, std::size_t count) {
            if (response.size() + count > MaxPlanBytes) throw Error("", "环境计划响应过大");
            response.append(bytes, count);
        }, job);
    } catch (const HttpStatusError& error) {
        if (error.status >= 500 || error.status == 429)
            throw NetworkError("Fusion 暂时不可用（HTTP " + std::to_string(error.status) + "）");
        status = error.status;
        response = error.body;
    } catch (const Error&) {
        throw;
    } catch (const std::exception& error) {
        throw NetworkError(std::string("网络请求失败，请检查网络或代理：") + error.what());
    }
    Json envelope;
    try {
        envelope = Json::parse(response);
    } catch (const Json::exception&) {
        throw NetworkError("Fusion 环境计划响应不是有效 JSON（HTTP " + std::to_string(status) + "）");
    }
    if (!envelope.is_object()) throw NetworkError("Fusion 环境计划响应格式无效");
    const auto code = envelope.find("code");
    if (status == 200 && code != envelope.end() && code->is_number_integer() && code->get<long long>() == 1) {
        const auto data = envelope.find("data");
        if (data == envelope.end() || !data->is_object()) throw Error("", "Fusion 环境计划缺少数据");
        EnvironmentPlan plan;
        try {
            plan = PlanFromJson(*data);
        } catch (const std::exception& error) {
            throw Error("", std::string("Fusion 环境计划格式不兼容：") + error.what());
        }
        ValidateArtifactUrls(plan, base);
        return plan;
    }
    std::string errorCode = "UNKNOWN";
    const auto data = envelope.find("data");
    if (data != envelope.end() && data->is_object()) {
        const auto found = data->find("errorCode");
        if (found != data->end() && found->is_string()) errorCode = found->get<std::string>();
    }
    const auto message = envelope.find("message");
    const auto detail = message != envelope.end() && message->is_string() ? message->get<std::string>() : std::string();
    if (request.target == "windows7") {
        throw Error("PLAN", "Win7 专用环境计划不可用；不会下载普通 Windows 组件。Fusion 返回 " + errorCode + "：" + detail);
    }
    throw Error("PLAN", "Fusion 环境计划失败（" + errorCode + "，HTTP " + std::to_string(status) + "）：" + detail);
}

void Download(const std::string& url, const fs::path& destination, const EnvironmentArtifact& artifact,
    const std::string& component) {
    InstallJob job;
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) throw FileFailure("创建制品缓存临时文件", destination, 0);
    RequireSpace(destination.parent_path(), artifact.size);
    std::uint64_t downloaded = 0;
    auto reported = std::chrono::steady_clock::now();
    Emit(component, "downloading", 0, artifact.size);
    try {
        ReadHttps(url, [&](const char* bytes, std::size_t count) {
            if (downloaded + count > artifact.size) throw Error("", "下载内容超过声明大小");
            output.write(bytes, static_cast<std::streamsize>(count));
            if (!output) throw FileFailure("写入制品缓存", destination, 0);
            downloaded += count;
            const auto now = std::chrono::steady_clock::now();
            if (now - reported >= std::chrono::milliseconds(500)) {
                Emit(component, "downloading", downloaded, artifact.size);
                reported = now;
            }
        }, job);
    } catch (const HttpStatusError& error) {
        output.close();
        throw Error("NETWORK", component + " 下载失败（HTTP " + std::to_string(error.status) + "）",
            error.status == 408 || error.status == 429 || error.status >= 500);
    } catch (const Error&) {
        output.close();
        throw;
    } catch (const std::exception& error) {
        output.close();
        throw NetworkError(component + " 下载连接中断：" + error.what());
    }
    output.flush();
    if (!output) throw FileFailure("写入制品缓存", destination, 0);
    output.close();
    if (downloaded != artifact.size)
        throw Error("INTEGRITY", component + " 下载文件大小或 SHA-256 不符", true);
    if (HashFilePath(destination) != artifact.sha256)
        throw Error("INTEGRITY", component + " 下载文件大小或 SHA-256 不符", true);
    Emit(component, "downloaded", downloaded, artifact.size);
}

}

EnvironmentPlan ResolvePlan(const ResolveRequest& request) {
    progress::Phase("resolving");
    return RetryRun("环境计划", [&] { return ResolveOnce(request); });
}

fs::path EnsureCached(const fs::path& cacheRoot, const EnvironmentArtifact& artifact, const std::string& component) {
    const auto directory = cacheRoot / artifact.sha256;
    const auto destination = directory / "artifact";
    if (ValidFile(destination, artifact.size, artifact.sha256)) {
        Emit(component, "cached", artifact.size, artifact.size);
        return destination;
    }
    if (PathExists(destination)) {
        RetryFile("移除无效的制品缓存", destination, [&] { RemoveFile(destination); });
    }
    if (artifact.url.empty()) throw Error("", "Fusion 未返回 " + component + " 的下载地址");
    RetryFile("创建制品缓存目录", directory, [&] { CreateDirectories(directory); });
    const auto partial = directory / "artifact.part";
    RetryRun(component, [&] { Download(artifact.url, partial, artifact, component); });
    RetryFile("激活已校验的制品缓存", destination, [&] { RenamePath(partial, destination); });
    return destination;
}

void Emit(const std::string& component, const std::string& phase, std::uint64_t downloaded, std::uint64_t total) {
    progress::Event(component, phase, downloaded, total);
    Json line{{"componentId", component}, {"phase", phase}, {"downloaded", downloaded}, {"total", total}};
    const auto percent = progress::Percent();
    line["percent"] = percent ? Json(*percent) : Json(nullptr);
    EmitLine(line);
}

}
