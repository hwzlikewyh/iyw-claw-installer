#pragma once
#include "windows_support.h"
#include <windows.management.deployment.h>
#include <windows.storage.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <future>
#include <stdexcept>

namespace setup::native_share {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;
using Manager = ABI::Windows::Management::Deployment::IPackageManager;
using Package = ABI::Windows::ApplicationModel::IPackage;

inline void Check(HRESULT status) {
    if (FAILED(status))
        throw std::runtime_error("注销 Windows 分享入口失败，系统错误：" + std::to_string(status));
}

inline bool MatchesLocation(const fs::path& location, const fs::path& expected) {
    auto normalized = location.lexically_normal();
    if (!normalized.has_filename()) normalized = normalized.parent_path();
    const auto& left = normalized.native();
    const auto right = expected.lexically_normal().native();
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline bool IsInstallLocation(Package* package, const fs::path& app) {
    ComPtr<ABI::Windows::ApplicationModel::IPackage7> external;
    ComPtr<ABI::Windows::Storage::IStorageFolder> folder;
    ComPtr<ABI::Windows::Storage::IStorageItem> item;
    Check(package->QueryInterface(IID_PPV_ARGS(&external)));
    Check(external->get_EffectiveLocation(&folder));
    if (!folder) throw std::runtime_error("Windows 未能确认分享入口的安装位置。");
    Check(folder.As(&item));
    HString path;
    Check(item->get_Path(path.GetAddressOf()));
    const fs::path location(path.GetRawBuffer(nullptr));
    return MatchesLocation(location, app) || MatchesLocation(location, app / L"native-share");
}

inline std::vector<std::wstring> OwnedRegistrations(Manager* manager, HSTRING family, const fs::path& app) {
    std::vector<std::wstring> names;
    ComPtr<__FIIterable_1_Windows__CApplicationModel__CPackage> packages;
    Check(manager->FindPackagesByUserSecurityIdPackageFamilyName(nullptr, family, &packages));
    ComPtr<__FIIterator_1_Windows__CApplicationModel__CPackage> cursor;
    Check(packages->First(&cursor));
    boolean more = false;
    Check(cursor->get_HasCurrent(&more));
    while (more) {
        ComPtr<Package> package;
        Check(cursor->get_Current(&package));
        if (IsInstallLocation(package.Get(), app)) {
            ComPtr<ABI::Windows::ApplicationModel::IPackageId> id;
            Check(package->get_Id(&id));
            HString name;
            Check(id->get_FullName(name.GetAddressOf()));
            names.emplace_back(name.GetRawBuffer(nullptr));
        }
        Check(cursor->MoveNext(&more));
    }
    return names;
}

inline void RemoveRegistration(Manager* manager, const std::wstring& name) {
    ComPtr<__FIAsyncOperationWithProgress_2_Windows__CManagement__CDeployment__CDeploymentResult_Windows__CManagement__CDeployment__CDeploymentProgress> removal;
    Check(manager->RemovePackageAsync(HStringReference(name.c_str()).Get(), &removal));
    ComPtr<ABI::Windows::Foundation::IAsyncInfo> info;
    Check(removal.As(&info));
    ABI::Windows::Foundation::AsyncStatus status;
    constexpr DWORD pollMs = 100;
    constexpr ULONGLONG timeoutMs = 120000;
    const auto started = GetTickCount64();
    for (;;) {
        Check(info->get_Status(&status));
        if (status != ABI::Windows::Foundation::AsyncStatus::Started) break;
        if (GetTickCount64() - started >= timeoutMs)
            throw std::runtime_error("等待 Windows 注销分享入口超时，应用文件已保留。请稍后重试。");
        Sleep(pollMs);
    }
    ComPtr<ABI::Windows::Management::Deployment::IDeploymentResult> result;
    Check(removal->GetResults(&result));
    HRESULT error = S_OK;
    Check(result->get_ExtendedErrorCode(&error));
    Check(error);
}

inline void Unregister(const fs::path& app) {
    constexpr DWORD firstExternalIdentityBuild = 19041;
    if (NativeWindowsVersion().dwBuildNumber < firstExternalIdentityBuild) return;
    std::async(std::launch::async, [&app] {
        Microsoft::WRL::Wrappers::RoInitializeWrapper apartment(RO_INIT_MULTITHREADED);
        Check(apartment);
        ComPtr<IInspectable> instance;
        Check(RoActivateInstance(HStringReference(RuntimeClass_Windows_Management_Deployment_PackageManager).Get(), &instance));
        ComPtr<Manager> manager;
        Check(instance.As(&manager));
        auto names = OwnedRegistrations(manager.Get(), HStringReference(L"IywAssistant.Desktop_yvw4kk77tj4e6").Get(), app);
        const auto legacy = OwnedRegistrations(manager.Get(), HStringReference(L"IywAssistant.ShareTarget_yvw4kk77tj4e6").Get(), app);
        names.insert(names.end(), legacy.begin(), legacy.end());
        for (const auto& name : names) RemoveRegistration(manager.Get(), name);
    }).get();
}
}
