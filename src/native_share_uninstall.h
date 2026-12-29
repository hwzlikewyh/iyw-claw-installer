#pragma once
#include "windows_support.h"
#include <windows.management.deployment.h>
#include <windows.storage.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <future>
#include <sstream>
#include <stdexcept>

namespace setup::native_share {
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HString;
using Microsoft::WRL::Wrappers::HStringReference;
using Manager = ABI::Windows::Management::Deployment::IPackageManager;
using Package = ABI::Windows::ApplicationModel::IPackage;

struct IdentityError : std::runtime_error {
    HRESULT code;
    IdentityError(HRESULT status, const std::string& message) : std::runtime_error(message), code(status) {}
};

inline void Check(HRESULT status, const char* action = "处理 Windows 应用身份失败") {
    if (SUCCEEDED(status)) return;
    std::ostringstream text;
    text << action << "，系统错误：0x" << std::uppercase << std::hex << static_cast<unsigned long>(status);
    throw IdentityError(status, text.str());
}

inline bool MatchesLocation(const fs::path& location, const fs::path& expected) {
    auto normalized = location.lexically_normal();
    if (!normalized.has_filename()) normalized = normalized.parent_path();
    const auto& left = normalized.native();
    const auto right = expected.lexically_normal().native();
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

inline fs::path FolderPath(const ComPtr<ABI::Windows::Storage::IStorageFolder>& folder) {
    ComPtr<ABI::Windows::Storage::IStorageItem> item;
    if (!folder) throw std::runtime_error("Windows 未能确认分享入口的安装位置。");
    Check(folder.As(&item));
    HString path;
    Check(item->get_Path(path.GetAddressOf()));
    return fs::path(path.GetRawBuffer(nullptr));
}

inline fs::path EffectivePath(Package* package) {
    ComPtr<ABI::Windows::ApplicationModel::IPackage8> external;
    Check(package->QueryInterface(IID_PPV_ARGS(&external)));
    HString path;
    Check(external->get_EffectiveExternalPath(path.GetAddressOf()));
    if (path.Length() == 0) throw std::runtime_error("无法读取 Windows 应用身份的外部位置。");
    return fs::path(path.GetRawBuffer(nullptr));
}

inline bool IsInstallLocation(Package* package, const fs::path& app) {
    const auto location = EffectivePath(package);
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

using Deployment = __FIAsyncOperationWithProgress_2_Windows__CManagement__CDeployment__CDeploymentResult_Windows__CManagement__CDeployment__CDeploymentProgress;
inline void WaitDeployment(const ComPtr<Deployment>& operation, const char* action) {
    ComPtr<ABI::Windows::Foundation::IAsyncInfo> info;
    Check(operation.As(&info));
    ABI::Windows::Foundation::AsyncStatus status;
    constexpr DWORD pollMs = 100;
    constexpr ULONGLONG timeoutMs = 120000;
    const auto started = GetTickCount64();
    for (;;) {
        Check(info->get_Status(&status));
        if (status != ABI::Windows::Foundation::AsyncStatus::Started) break;
        if (GetTickCount64() - started >= timeoutMs) {
            info->Cancel();
            throw std::runtime_error(std::string(action) + "，等待 Windows 包管理服务响应超时。请稍后重试。");
        }
        Sleep(pollMs);
    }
    ComPtr<ABI::Windows::Management::Deployment::IDeploymentResult> result;
    const auto outcome = operation->GetResults(&result);
    HRESULT error = S_OK;
    if (result) Check(result->get_ExtendedErrorCode(&error));
    Check(error, action);
    Check(outcome, action);
    if (!result) Check(E_UNEXPECTED, action);
}

inline void RemoveRegistration(Manager* manager, const std::wstring& name) {
    ComPtr<Deployment> removal;
    Check(manager->RemovePackageAsync(HStringReference(name.c_str()).Get(), &removal));
    WaitDeployment(removal, "注销 Windows 分享入口失败");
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
