#include "release.h"
#include "runtime-brand-assets.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <array>
#include <stdexcept>
#ifdef _WIN32
#include "payload.h"
#include <windows.h>
#endif

namespace setup {
void RequireBrandRuntime(const fs::path& executable) {
    if(Brand().id=="iyw")return;
    constexpr const char* Capability="IYW_BRAND_TARGETING_V1";
    const std::string marker=Capability;
    std::ifstream stream(executable,std::ios::binary);
    std::array<char,64*1024> block{};
    std::string tail;
    while(stream) {
        stream.read(block.data(),block.size());
        const auto bytes=tail+std::string(block.data(),static_cast<std::size_t>(stream.gcount()));
        if(bytes.find(marker)!=std::string::npos)return;
        tail=bytes.substr(bytes.size()>marker.size()?bytes.size()-marker.size():0);
    }
    throw std::runtime_error("当前公共 PC 包尚不支持品牌渠道更新，请发布兼容的公共 iyw-claw 包后重试。");
}

fs::path BrandConfigurationDirectory(const fs::path& root) {
#ifdef __APPLE__
    return root/fs::u8path(setup::Brand().name + ".app.branding");
#else
    return root/"config";
#endif
}

namespace {
void WriteBrandFile(const fs::path& path,const unsigned char* bytes,std::size_t count) {
    auto temporary=path;
    temporary += ".new";
#ifdef _WIN32
    RequirePlainPath(path);RequirePlainPath(temporary);
#else
    if(fs::is_symlink(path)||fs::is_symlink(temporary))throw std::runtime_error("品牌文件路径不能为链接。");
#endif
    std::ofstream stream(temporary,std::ios::binary|std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes),static_cast<std::streamsize>(count));
    stream.flush();
    if(!stream.good())throw std::runtime_error("品牌配置写入失败。");
    stream.close();
#ifdef _WIN32
    if(!MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
        throw std::runtime_error("品牌配置保存失败，系统错误："+std::to_string(GetLastError()));
#else
    fs::rename(temporary,path);
#endif
}
}

void PrepareBrandAssets(const fs::path& root) {
    if(Brand().preserve)return;
    const auto directory=BrandConfigurationDirectory(root)/"branding";
#ifdef _WIN32
    RequirePlainPath(directory);
#endif
    fs::create_directories(directory);
    WriteBrandFile(directory/IYW_RUNTIME_LOGO_NAME,RuntimeBrandLogo,sizeof(RuntimeBrandLogo));
    WriteBrandFile(directory/IYW_RUNTIME_ICON_NAME,RuntimeBrandIcon,sizeof(RuntimeBrandIcon));
}

fs::path InstalledBrandIcon(const fs::path& root) {
    if(Brand().preserve)return Brand().icon;
    return BrandConfigurationDirectory(root)/"branding"/IYW_RUNTIME_ICON_NAME;
}

namespace {
void FetchBrandPolicy(FileWork& work) {
    constexpr std::size_t MaxPolicyBytes = 32 * 1024;
    std::string body;
    const auto url = std::string(FusionBase) + "/app-updates/v1/brand-policy?brandId=" + Brand().id;
    try {
        ReadHttps(url, [&](const char* bytes, std::size_t count) {
            if (count > MaxPolicyBytes - body.size()) throw std::runtime_error("品牌权限响应过大");
            body.append(bytes,count);
        },work.job);
        const auto response = nlohmann::json::parse(body);
        const auto& policy = response.at("data");
        if (response.at("code") != 1 || policy.at("brandId") != Brand().id ||
            !policy.at("hiddenFeatures").is_array()) throw std::runtime_error("品牌权限响应无效");
        const auto revision = policy.at("revisionId").get<std::string>();
        if (revision.empty() || revision.size()>19 || revision[0]=='0' ||
            revision.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("品牌修订无效");
        for (const auto& key : policy.at("hiddenFeatures"))
            if (!key.is_string()) throw std::runtime_error("品牌功能标识无效");
        const auto json = policy.dump();
        WriteBrandFile(BrandConfigurationDirectory(work.progress.destination)/"brand-policy.json",
            reinterpret_cast<const unsigned char*>(json.data()),json.size());
        work.progress.events.push_back("已同步品牌功能配置，修订 " + revision);
    } catch (const std::exception&) {
        if (work.progress.cancellable) CheckCancel(work.job);
        work.progress.events.push_back("本次未能同步品牌功能配置，主程序将在联网后重试。");
    }
}
}

void SaveBrandConfiguration(FileWork& work) {
    FetchBrandPolicy(work);
    if(Brand().preserve)return;
    const auto value=nlohmann::json{
        {"schemaVersion",1},{"brandId",setup::Brand().id},{"displayName",setup::Brand().name},
        {"companyName",IYW_BRAND_COMPANY},
        {"productKey","iyw-claw"},{"identifier",setup::Brand().identifier},{"urlScheme",setup::Brand().scheme},
        {"logoFile","branding/" IYW_RUNTIME_LOGO_NAME},{"iconFile","branding/" IYW_RUNTIME_ICON_NAME},
        {"releaseId",setup::Brand().releaseId},{"promotionChannel",IYW_PROMOTION_CHANNEL}};
    const auto json=value.dump(2);
    WriteBrandFile(BrandConfigurationDirectory(work.progress.destination)/"branding.json",
        reinterpret_cast<const unsigned char*>(json.data()),json.size());
    work.progress.events.push_back("已保存安装品牌配置，主程序与后续更新共用 iyw-claw 发布包。");
}
}
