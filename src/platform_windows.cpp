#include "windows_support.h"
#include "command.h"
#include "payload.h"
#include "existing_install.h"
#ifdef _WIN32
#include <comdef.h>
#include <exdisp.h>
#include <shellapi.h>
#include <shldisp.h>
#include <wrl/client.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <array>
#include <fstream>
#include <stdexcept>
#include <vector>
#include "win7_prerequisites.inc"
#pragma comment(lib, "comsuppw.lib")
namespace setup {
const OSVERSIONINFOEXW& NativeWindowsVersion() {
    static const auto version=[] {
        using QueryVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
        const auto query=reinterpret_cast<QueryVersion>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlGetVersion"));
        OSVERSIONINFOEXW info{};info.dwOSVersionInfoSize=sizeof(info);
        if(!query || query(reinterpret_cast<OSVERSIONINFOW*>(&info))<0)throw std::runtime_error("无法识别 Windows 版本。");
        return info;
    }();
    return version;
}
DWORD WindowsProductEdition() {
    const auto& v=NativeWindowsVersion();
    DWORD edition=PRODUCT_UNDEFINED;
    GetProductInfo(v.dwMajorVersion,v.dwMinorVersion,v.wServicePackMajor,v.wServicePackMinor,&edition);
    return edition;
}
Platform CurrentPlatform() {
    const auto& version=NativeWindowsVersion();
    constexpr DWORD Windows7Major = 6, Windows7Minor = 1, Windows10Major = 10;
    if (version.dwMajorVersion == Windows7Major && version.dwMinorVersion == Windows7Minor)
        throw std::runtime_error("暂不支持 Win7 系统。");
    if (version.dwMajorVersion < Windows10Major)
        throw std::runtime_error("此安装向导需要 Windows 10 或更新系统。");
    using QueryMachine=BOOL(WINAPI*)(HANDLE,USHORT*,USHORT*);
    const auto queryMachine=reinterpret_cast<QueryMachine>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),"IsWow64Process2"));
    USHORT processMachine=0,nativeMachine=0;
    if(queryMachine && queryMachine(GetCurrentProcess(),&processMachine,&nativeMachine)) {
        if(nativeMachine==IMAGE_FILE_MACHINE_ARM64)return {"windows","aarch64"};
        if(nativeMachine==IMAGE_FILE_MACHINE_AMD64)return {"windows","x86_64"};
        if(nativeMachine==IMAGE_FILE_MACHINE_I386)return {"windows","i686"};
    }
    SYSTEM_INFO system{}; GetNativeSystemInfo(&system);
    const auto arch = system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? "x86_64" :
        system.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "aarch64" : "i686";
    return {"windows", arch};
}
fs::path DefaultInstallRoot() {
    const auto installed = FindExistingInstallRoot();
    if (!installed.empty()) return installed;
    std::array<wchar_t, MAX_PATH> local{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local.data())))
        throw std::runtime_error("无法读取当前用户应用目录。");
    return fs::path(local.data()) / setup::Brand().nameW;
}
fs::path ApplicationCacheDirectory() {
    std::array<wchar_t, MAX_PATH> local{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, local.data())))
        throw std::runtime_error("无法读取当前用户缓存目录。");
    return fs::path(local.data()) / Brand().identifierW / L"app-updates";
}
fs::path UserHome(){
    wchar_t path[MAX_PATH]{};
    if(FAILED(SHGetFolderPathW(nullptr,CSIDL_PROFILE,nullptr,SHGFP_TYPE_CURRENT,path)))
        throw std::runtime_error("无法读取当前用户目录。");return fs::path(path);
}
fs::path InstallUnifiedInstaller(const fs::path& root) {
    wchar_t buffer[32768]{};
    constexpr DWORD capacity = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
    const auto length = GetModuleFileNameW(nullptr, buffer, capacity);
    if (!length || length >= capacity) throw std::runtime_error("无法定位统一安装向导自身。");
    const fs::path source(buffer, buffer + length);
    const fs::path destination = root / "installer" / fs::u8path(setup::Brand().installerName + ".exe");
    const fs::path markerPath = destination.parent_path() / "unified-installer.v1";
    std::error_code equivalentError;
    if (fs::equivalent(source, destination, equivalentError) && !equivalentError) {
        VerifySignature(source);
        std::ofstream marker(markerPath, std::ios::binary | std::ios::trunc);
        if (!marker) throw std::runtime_error("无法保存统一安装向导版本标记。");
        marker << "1\n";
        return destination;
    }
    VerifySignature(source);
    fs::create_directories(destination.parent_path());
    const fs::path temporary = destination.wstring() + L".new";
    fs::copy_file(source, temporary, fs::copy_options::overwrite_existing);
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(temporary);
        throw std::runtime_error("无法保存统一安装向导。");
    }
    std::ofstream marker(markerPath, std::ios::binary | std::ios::trunc);
    if (!marker) throw std::runtime_error("无法保存统一安装向导版本标记。");
    marker << "1\n";
    return destination;
}
bool ReuseApplication(const Release& release,FileWork& work){
    if(work.directPayload&&(fs::exists(work.progress.destination/"staging/direct-install.json")||
                           fs::exists(work.progress.destination/LegacyPendingMarker)))return false;
    const auto executable=work.progress.destination/"app/iyw-claw.exe";
    if(!fs::is_regular_file(executable))return false;
    try{
        auto appLock=OpenLocked(executable);
        RequireAppVersion(executable,release.version,work);
        VerifySignature(executable);
        RequireBrandRuntime(executable);
        if(work.directPayload) {
            for(const auto* path:{"resources/bundle/index.html","xinghe-resources/runtime.json","native-share/config.json","native-share/register.ps1","native-share/share-resources.ps1","native-share/IywAssistant.ShareTarget.msix","installer/webview2-setup.exe"})
                if(!fs::is_regular_file(work.progress.destination/"app"/fs::u8path(path)))return false;
        }
        work.retainedFiles.emplace_back(appLock.release(),HandleClose{});
    }catch(const std::exception&){return false;}
    work.progress.events.push_back("主程序版本与签名匹配，复用已安装的应用，跳过下载与重装。");
    work.progress.detail="检测到相同稳定版，正在复用主程序";work.job.Publish(work.progress);return true;
}
void CheckSystem(FileWork& work){
    const auto platform=CurrentPlatform();
    const auto& os=NativeWindowsVersion();
    work.progress.checks.push_back("系统："+platform.target+" / "+platform.arch+"，版本 "+
        std::to_string(os.dwMajorVersion)+"."+std::to_string(os.dwMinorVersion)+"."+std::to_string(os.dwBuildNumber)+
        (os.wProductType==VER_NT_WORKSTATION?"，工作站":"，服务器")+"，SKU "+std::to_string(WindowsProductEdition()));
    CheckWindowsPowerShell(platform,work);
    work.progress.checks.push_back(platform.target=="windows7"?"WebView2：使用 Win7 安装包内固定 109 运行库。":
        "WebView2：安装时快速检测，缺失时补齐微软运行库。");
    work.job.Publish(work.progress);
}
void FinishDeployment(FileWork& work,bool success){if(work.directPayload)FinishDirectInstall(work,success);}
fs::path CreateStaging() {
    GUID id{}; wchar_t text[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, 40)) throw std::runtime_error("无法创建安装任务标识。");
    const auto directory = fs::temp_directory_path() / (std::wstring(L"yuan-setup-") + text);
    if (!fs::create_directory(directory)) throw std::runtime_error("无法创建独立的下载缓存目录。");
    return directory;
}
Handle OpenLocked(const fs::path& path) {
    Handle handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (handle.get() == INVALID_HANDLE_VALUE) throw std::runtime_error("无法锁定安装包，请关闭占用文件的程序。");
    return handle;
}
std::string FileVersion(const fs::path& path) {
    DWORD unused = 0;
    const auto size = GetFileVersionInfoSizeW(path.c_str(), &unused);
    if (!size) return {};
    std::vector<char> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return {};
    VS_FIXEDFILEINFO* info = nullptr; UINT count = 0;
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &count) || count < sizeof(*info)) return {};
    return std::to_string(HIWORD(info->dwFileVersionMS)) + "." +
        std::to_string(LOWORD(info->dwFileVersionMS)) + "." + std::to_string(HIWORD(info->dwFileVersionLS));
}
namespace {
std::string EncodedPath(const fs::path& path) {
    const auto bytes=path.u8string();
    constexpr DWORD flags=CRYPT_STRING_BASE64|CRYPT_STRING_NOCRLF;
    DWORD size=0;
    const auto data=reinterpret_cast<const BYTE*>(bytes.data());
    const auto length=static_cast<DWORD>(bytes.size());
    if(!CryptBinaryToStringA(data,length,flags,nullptr,&size))throw std::runtime_error("无法编码应用文件路径。");
    std::string encoded(size,'\0');
    if(!CryptBinaryToStringA(data,length,flags,encoded.data(),&size))throw std::runtime_error("无法编码应用文件路径。");
    encoded.resize(size);
    return encoded;
}
std::string NativeAppVersion(const fs::path& path, FileWork& work) {
    // 在独立的原生进程中读取固定版本字段，避免 32 位向导映射大型 EXE 时耗尽地址空间。
    const auto ps=NativeSystemDirectory()/L"WindowsPowerShell/v1.0/powershell.exe";
    const auto output=work.staging/"app-version.log";
    const std::string command=
        "& { param($p) $ErrorActionPreference='Stop'; "
        "$v=[Diagnostics.FileVersionInfo]::GetVersionInfo([Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($p))); "
        "if(!$v.FileVersion -and !$v.FileMajorPart -and !$v.FileMinorPart -and !$v.FileBuildPart){exit 1}; "
        "[Console]::Write(('{0}.{1}.{2}' -f $v.FileMajorPart,$v.FileMinorPart,$v.FileBuildPart)) }";
    const auto code=RunCommand({ps,{"-NoLogo","-NoProfile","-NonInteractive","-Command",command,"'"+EncodedPath(path)+"'"},output,30});
    if(code!=0)return {};
    const auto value=ReadOutput(output);
    if(value.empty()||value.size()>sizeof("65535.65535.65535")-1||
       value.find_first_not_of("0123456789.")!=std::string::npos)return {};
    return value;
}
}
void RequireAppVersion(const fs::path& path, const std::string& expected, FileWork& work) {
    auto actual=FileVersion(path);
    if(actual.empty()){
        const auto error=GetLastError();
        work.progress.events.push_back("向导未能读取 "+path.filename().u8string()+" 的版本资源，Windows 错误 "+
            std::to_string(error)+"；使用系统进程复核。");
        actual=NativeAppVersion(path,work);
        if(actual.empty())throw std::runtime_error("无法读取应用入口版本；目标版本 "+expected+
            "，Windows 错误 "+std::to_string(error)+"。详见 app-version.log.stderr。");
    }
    if(actual!=expected)throw std::runtime_error("应用入口版本 "+actual+" 与目标版本 "+expected+" 不一致。");
}
namespace {
using Microsoft::WRL::ComPtr;
ComPtr<IShellDispatch2> ShellForView(const ComPtr<IDispatch>& document) {
    ComPtr<IShellFolderViewDual> folder;
    ComPtr<IDispatch> application;
    ComPtr<IShellDispatch2> shell;
    if (!document || FAILED(document.As(&folder)) || !folder) return {};
    if (folder->get_Application(&application) != S_OK || !application) return {};
    if (FAILED(application.As(&shell))) return {};
    return shell;
}
ComPtr<IShellDispatch2> FolderWindowShell(const ComPtr<IDispatch>& entry, const fs::path& explorer) {
    ComPtr<IWebBrowser2> browser;
    if (!entry || FAILED(entry.As(&browser)) || !browser) return {};
    _bstr_t path;
    if (browser->get_FullName(path.GetAddress()) != S_OK || !path.length()) return {};
    if (_wcsicmp(path, explorer.c_str()) != 0) return {};
    ComPtr<IDispatch> document;
    if (browser->get_Document(&document) != S_OK) return {};
    return ShellForView(document);
}
ComPtr<IShellDispatch2> ExplorerWindowShell(IShellWindows& windows) {
    long count = 0;
    if (windows.get_Count(&count) != S_OK) return {};
    const auto explorer = NativeSystemDirectory().parent_path() / L"explorer.exe";
    // Item 用 VT_I4 表示窗口序号，VT_UI4 会改按窗口类型查询。
    for (long index = 0; index < count; ++index) {
        ComPtr<IDispatch> entry;
        if (windows.Item(_variant_t(index), &entry) != S_OK) continue;
        if (auto shell = FolderWindowShell(entry, explorer)) return shell;
    }
    return {};
}
ComPtr<IShellDispatch2> DesktopShell(IShellWindows& windows) {
    _variant_t desktop(static_cast<long>(CSIDL_DESKTOP)), empty;
    long hwnd = 0;
    ComPtr<IDispatch> dispatch;
    const auto status = windows.FindWindowSW(&desktop, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &dispatch);
    if (status == S_FALSE || status == E_NOINTERFACE || (status == S_OK && !dispatch)) return {};
    if (status != S_OK) throw std::runtime_error("查询 Windows 桌面失败。HRESULT " + std::to_string(status));
    ComPtr<IServiceProvider> services;
    ComPtr<IShellBrowser> browser;
    ComPtr<IShellView> view;
    ComPtr<IDispatch> background;
    if (FAILED(dispatch.As(&services)) || !services) return {};
    if (services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser)) != S_OK || !browser) return {};
    if (browser->QueryActiveShellView(&view) != S_OK || !view) return {};
    if (view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background)) != S_OK) return {};
    return ShellForView(background);
}
void LaunchFromDesktop(const fs::path& executable, bool restoreSession) {
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)
        throw std::runtime_error("初始化 Windows 桌面接口失败。HRESULT " + std::to_string(apartment.result));
    ComPtr<IShellWindows> windows;
    const auto status = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows));
    if (status != S_OK || !windows)
        throw std::runtime_error("无法连接 Windows 桌面。HRESULT " + std::to_string(status));
    // 仅在启动前尝试已打开的资源管理器窗口。提权向导不能直接启动应用。
    auto shell = DesktopShell(*windows.Get());
    if (!shell) shell = ExplorerWindowShell(*windows.Get());
    if (!shell) throw std::runtime_error("请先打开文件资源管理器再试，或从开始菜单打开" + Brand().name + "。");
    const auto result = shell->ShellExecute(_bstr_t(executable.c_str()), _variant_t(restoreSession ? L"--restore-installer-session" : L""),
        _variant_t(executable.parent_path().parent_path().c_str()), _variant_t(L"open"), _variant_t(static_cast<long>(SW_SHOWNORMAL)));
    if (result != S_OK) throw std::runtime_error("Windows 未确认启动。请检查应用是否已打开。HRESULT " + std::to_string(result));
}
void StartDesktopApp(const fs::path& executable, bool restoreSession) {
    if (IsUserAnAdmin()) {
        LaunchFromDesktop(executable, restoreSession);
        return;
    }
    STARTUPINFOW start{}; start.cb = sizeof(start); PROCESS_INFORMATION process{};
    // 子进程可能在主程序退出后继续运行，工作目录不能占用待替换的 app。
    const auto directory = executable.parent_path().parent_path();
    std::wstring command = L"\"" + executable.wstring() + L"\"";
    if (restoreSession) command += L" --restore-installer-session";
    const BOOL started = CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, 0,
        nullptr, directory.c_str(), &start, &process);
    if (!started) throw std::runtime_error("启动" + Brand().name + "失败。系统错误：" + std::to_string(GetLastError()));
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
}
}
void LaunchInstalled(const Snapshot& state, bool restoreSession) {
    if (state.phase != Phase::Complete || state.executable.empty() || !fs::is_regular_file(state.executable))
        throw std::runtime_error("安装尚未完成，无法启动" + Brand().name + "。");
    StartDesktopApp(state.executable, restoreSession);
}
void LaunchExistingForUpdate(const fs::path& root) {
    if (root.empty() || !root.is_absolute() || root == root.root_path()) return;
    const auto executable = root / "app" / "iyw-claw.exe";
    if (!fs::is_regular_file(executable)) return;
    VerifySignature(executable);
    StartDesktopApp(executable, true);
}
}
#endif
