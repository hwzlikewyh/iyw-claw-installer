#pragma once
#include "native_identity_package.h"
#include <fstream>

namespace setup::native_share {
using Json = nlohmann::json;
namespace DeploymentApi = ABI::Windows::Management::Deployment;
namespace AppModel = ABI::Windows::ApplicationModel;
namespace Foundation = ABI::Windows::Foundation;
inline constexpr DWORD ExternalIdentityBuild = 19041;

struct Registration {
    ComPtr<Package> package;
    std::wstring fullName, publisher;
    fs::path location;
};

inline Registration CurrentRegistration(Manager* manager) {
    ComPtr<__FIIterable_1_Windows__CApplicationModel__CPackage> packages;
    Check(manager->FindPackagesByUserSecurityIdPackageFamilyName(nullptr, HStringReference(MainFamily).Get(), &packages));
    ComPtr<__FIIterator_1_Windows__CApplicationModel__CPackage> cursor;
    Check(packages->First(&cursor));
    boolean more = false;
    Check(cursor->get_HasCurrent(&more));
    if (!more) return {};
    Registration result;
    Check(cursor->get_Current(&result.package));
    Check(cursor->MoveNext(&more));
    if (more) throw std::runtime_error("当前用户存在多个应用身份记录，已保留原记录。");
    ComPtr<AppModel::IPackageId> id;
    Check(result.package->get_Id(&id));
    HString name, publisher;
    Check(id->get_FullName(name.GetAddressOf()));
    Check(id->get_Publisher(publisher.GetAddressOf()));
    result.fullName = name.GetRawBuffer(nullptr);
    result.publisher = publisher.GetRawBuffer(nullptr);
    result.location = EffectivePath(result.package.Get());
    return result;
}

inline bool IsHealthy(const Registration& current, const MainIdentity& expected) {
    if (!current.package || current.fullName != expected.fullName || current.publisher != expected.publisher ||
        !MatchesLocation(current.location, expected.app)) return false;
    ComPtr<AppModel::IPackage3> info;
    Check(current.package.As(&info));
    ComPtr<AppModel::IPackageStatus> status;
    Check(info->get_Status(&status));
    boolean healthy = false;
    Check(status->VerifyIsOK(&healthy));
    if (healthy) CheckInstalledFiles(current.package.Get(), expected);
    return healthy;
}

inline ComPtr<Foundation::IUriRuntimeClass> FileUri(const fs::path& path) {
    constexpr DWORD maxUriChars = 65536;
    DWORD size = maxUriChars;
    std::wstring url(size, L'\0');
    Check(UrlCreateFromPathW(path.c_str(), url.data(), &size, 0), "无法转换本机身份包位置");
    ComPtr<Foundation::IUriRuntimeClassFactory> factory;
    Check(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Foundation_Uri).Get(), IID_PPV_ARGS(&factory)));
    ComPtr<Foundation::IUriRuntimeClass> uri;
    Check(factory->CreateUri(HStringReference(url.c_str()).Get(), &uri));
    return uri;
}

inline void AddPackage(Manager* manager, const fs::path& app) {
    ComPtr<DeploymentApi::IPackageManager9> service;
    Check(manager->QueryInterface(IID_PPV_ARGS(&service)), "Windows 不支持外部位置应用包");
    ComPtr<IInspectable> instance;
    Check(RoActivateInstance(HStringReference(RuntimeClass_Windows_Management_Deployment_AddPackageOptions).Get(), &instance));
    ComPtr<DeploymentApi::IAddPackageOptions> options;
    Check(instance.As(&options));
    Check(options->put_ExternalLocationUri(FileUri(app).Get()));
    Check(options->put_ForceUpdateFromAnyVersion(true));
    ComPtr<Deployment> operation;
    Check(service->AddPackageByUriAsync(FileUri(app / MsixName).Get(), options.Get(), &operation), "提交 Windows 应用身份失败");
    WaitDeployment(operation, "注册 Windows 应用身份失败");
}

inline void RegisterPackage(Manager* manager, const MainIdentity& expected) {
    constexpr HRESULT inUse = HRESULT_FROM_WIN32(ERROR_PACKAGES_IN_USE);
    constexpr std::array<DWORD, 2> retryMs{1000, 2000};
    for (std::size_t attempt = 0; ; ++attempt) {
        try { AddPackage(manager, expected.app); break; }
        catch (const IdentityError& error) {
            if (error.code != inUse || attempt == retryMs.size()) throw;
            Sleep(retryMs[attempt]);
        }
    }
    if (!IsHealthy(CurrentRegistration(manager), expected))
        throw std::runtime_error("Windows 已登记的应用身份版本、位置或状态不正确。");
}

inline void InstallIdentity(Manager* manager, FileWork& work, const fs::path& state) {
    const auto identity = ReadIdentity(work.progress.destination / L"app");
    const auto current = CurrentRegistration(manager);
    if (current.package && current.publisher != identity.publisher)
        throw std::runtime_error("当前用户的 Windows 应用身份发布者不匹配，已保留原记录。");
    if (!IsHealthy(current, identity)) {
        if (fs::exists(state)) throw std::runtime_error("Windows 应用身份备份已存在，请重新运行安装向导。");
        Json original = Json::array();
        if (current.package) original.push_back({{"Location", current.location.u8string()},
            {"FullName", fs::path(current.fullName).u8string()}});
        WriteDurableJSON(state, {{"Name", MainName}, {"Publisher", fs::path(identity.publisher).u8string()},
            {"Original", original}, {"Target", fs::path(identity.fullName).u8string()}});
        RegisterPackage(manager, identity);
    }
    work.progress.events.push_back("Windows 已确认当前用户的应用身份、启动入口和资源。");
    try {
        const auto legacy = OwnedRegistrations(manager, HStringReference(L"IywAssistant.ShareTarget_yvw4kk77tj4e6").Get(), identity.app);
        for (const auto& name : legacy) RemoveRegistration(manager, name);
    } catch (const std::exception& error) {
        work.progress.events.push_back(std::string("旧分享入口暂未清理：") + error.what());
    }
}

inline void RestoreIdentity(Manager* manager, const fs::path& app, const Json& state) {
    const auto& original = state.at("Original");
    if (!original.is_array() || original.size() > 1) throw std::runtime_error("原身份记录无效。");
    const auto current = CurrentRegistration(manager);
    const auto target = state.value("Target", std::string{});
    const bool owned = current.package && MatchesLocation(current.location, app) &&
        (target.empty() || fs::path(current.fullName).u8string() == target);
    if (original.empty()) {
        if (owned) RemoveRegistration(manager, current.fullName);
        return;
    }
    const auto location = fs::u8path(original.front().at("Location").get<std::string>());
    const auto name = original.front().at("FullName").get<std::string>();
    if (current.package && !owned) {
        if (MatchesLocation(current.location, location) && fs::path(current.fullName).u8string() == name) return;
        throw std::runtime_error("应用身份已被其他安装修改，已保留当前记录。");
    }
    if (!location.is_absolute() || location.root_name().wstring().size() != 2 || location.filename() != L"app")
        throw std::runtime_error("原应用身份的安装位置无效。");
    const auto expected = ReadIdentity(location);
    if (fs::path(expected.fullName).u8string() != name || fs::path(expected.publisher).u8string() != state.at("Publisher"))
        throw std::runtime_error("原应用的签名身份与备份不一致。");
    if (!IsHealthy(current, expected)) RegisterPackage(manager, expected);
}

// 系统策略和签名仍由 Windows 部署服务裁决。主身份注册、回滚均不执行应用目录中的脚本。
inline bool UseNativeIdentity(FileWork& work, bool restore) {
    const auto state = work.deployment / "native-identity.json";
    RequirePlainPath(state);
    Json saved;
    if (restore) {
        if (fs::file_size(state) > MiB) throw std::runtime_error("应用身份备份记录过大。");
        std::ifstream file(state);
        saved = Json::parse(file);
        if (saved.at("Name") != MainName) return false;
    }
    std::async(std::launch::async, [&] {
        Microsoft::WRL::Wrappers::RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
        Check(apartment);
        ComPtr<IInspectable> instance;
        Check(RoActivateInstance(HStringReference(RuntimeClass_Windows_Management_Deployment_PackageManager).Get(), &instance));
        ComPtr<Manager> manager;
        Check(instance.As(&manager));
        if (restore) RestoreIdentity(manager.Get(), work.progress.destination / L"app", saved);
        else InstallIdentity(manager.Get(), work, state);
    }).get();
    return true;
}
}
