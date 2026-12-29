#pragma once
#include "native_share_uninstall.h"
#include "payload.h"
#include <appxpackaging.h>
#include <shlwapi.h>
#include <set>
#pragma comment(lib, "shlwapi.lib")

namespace setup::native_share {
inline constexpr wchar_t MainFamily[] = L"IywAssistant.Desktop_yvw4kk77tj4e6";
inline constexpr wchar_t MainId[] = L"IywAssistant.Desktop_yvw4kk77tj4e6!Share.Hub";
inline constexpr char MainName[] = "IywAssistant.Desktop";
inline constexpr char MsixName[] = "native-share/IywAssistant.ShareTarget.msix";

struct MainIdentity {
    fs::path app;
    Handle msixLock, executableLock;
    std::wstring fullName, publisher;
    std::set<fs::path> resources;
};

// AppxPackaging 返回的字符串使用任务分配器。只从验签后的清单读取应用标识和入口。
template<typename Read>
std::wstring AppxString(Read read) {
    wchar_t* value = nullptr;
    const auto status = read(&value);
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(value, CoTaskMemFree);
    Check(status, "读取 Windows 应用身份清单失败");
    if (!value || !*value) throw std::runtime_error("Windows 应用身份字段为空。");
    return value;
}

inline ComPtr<IAppxFactory> AppxReader() {
    ComPtr<IAppxFactory> factory;
    Check(CoCreateInstance(__uuidof(AppxFactory), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)),
        "无法打开 Windows 包清单服务");
    return factory;
}

inline ComPtr<IStream> AppxStream(const fs::path& path) {
    ComPtr<IStream> input;
    Check(SHCreateStreamOnFileEx(path.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE,
        FILE_ATTRIBUTE_NORMAL, FALSE, nullptr, &input), "无法读取 Windows 应用身份文件");
    return input;
}

inline void CheckEntry(IAppxManifestReader* manifest) {
    ComPtr<IAppxManifestApplicationsEnumerator> entries;
    Check(manifest->GetApplications(&entries));
    ComPtr<IAppxManifestApplication> entry;
    Check(entries->GetCurrent(&entry));
    BOOL more = FALSE;
    Check(entries->MoveNext(&more));
    const auto id = AppxString([&](LPWSTR* value) { return entry->GetAppUserModelId(value); });
    const auto exe = AppxString([&](LPWSTR* value) { return entry->GetStringValue(L"Executable", value); });
    if (more || id != MainId || exe != L"iyw-claw.exe")
        throw std::runtime_error("Windows 应用身份清单中的启动入口与原助理不匹配。");
}

inline std::wstring CheckManifest(IAppxManifestReader* manifest, std::wstring& publisher) {
    ComPtr<IAppxManifestPackageId> id;
    Check(manifest->GetPackageId(&id));
    const auto family = AppxString([&](LPWSTR* value) { return id->GetPackageFamilyName(value); });
    if (family != MainFamily) throw std::runtime_error("Windows 身份包系列或发布者不匹配。");
    CheckEntry(manifest);
    publisher = AppxString([&](LPWSTR* value) { return id->GetPublisher(value); });
    return AppxString([&](LPWSTR* value) { return id->GetPackageFullName(value); });
}

inline std::set<fs::path> ReadResources(IAppxPackageReader* reader) {
    std::set<fs::path> files;
    ComPtr<IAppxFilesEnumerator> cursor;
    Check(reader->GetPayloadFiles(&cursor));
    BOOL more = FALSE;
    Check(cursor->GetHasCurrent(&more));
    while (more) {
        ComPtr<IAppxFile> file;
        Check(cursor->GetCurrent(&file));
        const fs::path name(AppxString([&](LPWSTR* value) { return file->GetName(value); }));
        const auto relative = PayloadRelative("app/" + name.generic_u8string()).lexically_relative(L"app");
        const bool pri = !relative.has_parent_path() && relative.extension() == L".pri";
        const bool icon = relative.parent_path() == L"Assets" && relative.extension() == L".png";
        if (pri || icon) files.insert(relative);
        Check(cursor->MoveNext(&more));
    }
    for (const auto* required : {L"resources.pri", L"Assets/Square44x44Logo.png", L"Assets/Square150x150Logo.png"})
        if (!files.count(required)) throw std::runtime_error("签名身份包缺少必要的分享资源。");
    return files;
}

inline MainIdentity ReadIdentity(const fs::path& app) {
    const auto package = app / MsixName, executable = app / L"iyw-claw.exe";
    RequirePlainPath(package);
    RequirePlainPath(executable);
    MainIdentity identity{app, OpenLocked(package), OpenLocked(executable)};
    VerifyIdentitySignatures(package, executable);
    ComPtr<IAppxPackageReader> reader;
    Check(AppxReader()->CreatePackageReader(AppxStream(package).Get(), &reader), "无法读取已签名的 MSIX 身份包");
    ComPtr<IAppxManifestReader> manifest;
    Check(reader->GetManifest(&manifest));
    identity.fullName = CheckManifest(manifest.Get(), identity.publisher);
    identity.resources = ReadResources(reader.Get());
    return identity;
}

inline void CheckInstalledFiles(Package* package, const MainIdentity& expected) {
    ComPtr<ABI::Windows::Storage::IStorageFolder> folder;
    Check(package->get_InstalledLocation(&folder));
    const auto installed = FolderPath(folder);
    ComPtr<IAppxManifestReader> manifest;
    Check(AppxReader()->CreateManifestReader(AppxStream(installed / L"AppxManifest.xml").Get(), &manifest),
        "无法回读 Windows 已登记的应用清单");
    std::wstring publisher;
    if (CheckManifest(manifest.Get(), publisher) != expected.fullName || publisher != expected.publisher)
        throw std::runtime_error("Windows 已登记的身份与签名清单不匹配。");
    for (const auto& name : expected.resources) {
        RequirePlainPath(expected.app / name);
        if (HashFile(installed / name) != HashFile(expected.app / name))
            throw std::runtime_error("已注册的资源与应用不匹配：" + name.u8string());
    }
}
}
