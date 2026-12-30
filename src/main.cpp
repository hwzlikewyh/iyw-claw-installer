#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <shobjidl_core.h>
#endif
#include "window.h"
#include "release.h"
#include <wx/app.h>
#include <wx/image.h>
#include <wx/msgdlg.h>
#include <wx/snglinst.h>
#include <wx/utils.h>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <iostream>
#ifdef _WIN32
#include "payload_elevation.h"
#ifdef IYW_GPUI_SOURCE
#include "payload.h"
#endif
#include "install_location.h"
#include "command.h"
#include "win7_restart.h"
#endif

namespace {
std::optional<setup::UpdateRequest> ParseUpdateRequest(int argc, wxChar** argv) {
    std::map<std::string, std::string> values;
    bool update = false;
    bool silent = false;
    bool accepted = false;
    for (int index = 1; index < argc; ++index) {
        const wxString argument(argv[index]);
        if (argument == wxS("--update-mode")) { update = true; continue; }
        if (argument == wxS("--update-silent")) { update = true; silent = true; continue; }
        if (argument == wxS("--update-accepted")) { accepted = true; continue; }
        if (argument == wxS("--restore-installer-session")) continue;
        if (!argument.StartsWith(wxS("--update-"))) continue;
        if (index + 1 >= argc) throw std::runtime_error("统一更新参数不完整。");
        values[argument.Mid(9).ToUTF8().data()] = wxString(argv[++index]).ToUTF8().data();
    }
    if (!update) return std::nullopt;
    const auto required = [&values](const char* key) -> const std::string& {
        const auto found = values.find(key);
        if (found == values.end() || found->second.empty())
            throw std::runtime_error("统一更新缺少必要参数。");
        return found->second;
    };
    setup::UpdateRequest request;
    request.destination = setup::fs::u8path(required("install-dir"));
    request.packageCache = setup::fs::u8path(required("package-cache"));
    request.channel = values.find("channel") != values.end() ? values.at("channel") : "stable";
    if (const auto found = values.find("release-id"); found != values.end())
        request.releaseId = found->second;
    request.requestURL = required("url");
    request.accessToken = values.find("token") != values.end() ? values.at("token") : values["access-token"];
    wxString displayed;
    long percent = 0;
    if (wxGetEnv(wxS("IYW_UPDATE_DISPLAY_PERCENT"), &displayed) && displayed.ToLong(&percent)
        && percent >= 0 && percent < 100) request.displayStart = static_cast<unsigned>(percent);
    request.silent = silent;
    request.acceptedHandoff = accepted;
    if ((request.channel != "stable" && request.channel != "beta") ||
        (!request.releaseId.empty() && request.releaseId.find_first_not_of("0123456789") != std::string::npos))
        throw std::runtime_error("更新通道或发布身份不受支持。");
    request.release.version = required("version");
    request.release.url = request.requestURL;
    request.release.sha256 = required("sha256");
    request.release.signature = values["signature"];
    request.release.packageKind=values["package-kind"];
    request.release.releaseId=request.releaseId;
    request.release.channel=request.channel;
    if(!request.release.packageKind.empty()&&request.release.packageKind!="nsis"&&request.release.packageKind!="app_payload_zip")throw std::runtime_error("不支持此更新包类型。");
    if(request.release.packageKind=="app_payload_zip"&&request.release.signature.empty())throw std::runtime_error("应用载荷缺少发布签名。");
    if(values.count("parent-pid")) {
        const auto& id=values.at("parent-pid");
        if(id.empty()||id.find_first_not_of("0123456789")!=std::string::npos)throw std::runtime_error("更新父进程无效。");
        const auto parsed=std::stoull(id);if(parsed==0||parsed>0xffffffffULL)throw std::runtime_error("更新父进程超出范围。");
        request.parentPid=static_cast<unsigned>(parsed);request.readyFile=setup::fs::u8path(required("ready-file"));
    }
    std::size_t parsedSize = 0;
    const auto& sizeText = required("size");
    request.release.size = std::stoull(sizeText, &parsedSize);
    if (parsedSize != sizeText.size()) throw std::runtime_error("更新包大小参数无效。");
    static const std::set<std::string> allowed{
        "accepted", "access-token", "install-dir", "package-cache", "channel", "release-id", "url", "token",
        "version", "sha256", "size", "signature", "package-kind", "parent-pid", "ready-file",
    };
    for (const auto& [key, value] : values) {
        (void)value;
        if (allowed.find(key) == allowed.end()) throw std::runtime_error("统一更新包含未知参数。");
    }
    std::string error;
    if (!setup::ValidateRequestedRelease(request.release, error)) throw std::runtime_error(error);
    if (request.destination.empty() || !request.destination.is_absolute() ||
        !setup::fs::is_regular_file(request.packageCache))
        throw std::runtime_error("统一更新缓存或安装目录无效。");
    return request;
}
#ifdef _WIN32
bool CanStartInstallation(const std::optional<setup::UpdateRequest>& request) {
    try {
        setup::CurrentPlatform();
        return true;
    } catch (const std::exception& error) {
        if (request && request->parentPid) setup::ReportUpdateFailure(*request, error.what());
        if (!request || !request->silent)
            wxMessageBox(wxString::FromUTF8(error.what()), BrandText(wxS("原助理安装向导")), wxOK | wxICON_WARNING);
        return false;
    }
}
#endif
}

class InstallerApp : public wxApp {
    std::unique_ptr<wxSingleInstanceChecker> instance_;
    bool capabilityMode_ = false;
    int processResult_ = 0;
public:
    int OnRun() override { return capabilityMode_ ? processResult_ : wxApp::OnRun(); }
    bool OnInit() override {
        setup::PrepareBrandEnvironment();
#ifdef _WIN32
        // 更新调用继承的 app 工作目录会被本进程锁定，必须在线程启动前释放。
        try {
            setup::fs::current_path(setup::fs::temp_directory_path());
        } catch (const std::exception&) {
            wxMessageBox(wxS("无法切换安装向导工作目录，请检查系统临时目录后重试。"),
                wxS("无法启动安装向导"), wxOK | wxICON_ERROR);
            return false;
        }
        (void)SetCurrentProcessExplicitAppUserModelID((setup::Brand().identifierW + L".installer").c_str());
        if(argc==4&&wxString(argv[1])==wxS("--elevated-worker")) {
            capabilityMode_=true;
            try {
                unsigned long parent=0;
                if(!wxString(argv[3]).ToULong(&parent)||!parent||parent>0xffffffffUL)throw std::runtime_error("安装调用方编号无效。");
                processResult_=setup::RunElevatedInstall(setup::fs::path(wxString(argv[2]).ToStdWstring()),static_cast<unsigned>(parent));
            }catch(const std::exception&){processResult_=1;}
            return true;
        }
        if(argc==3&&wxString(argv[1])==wxS("--wmf-elevated-worker")) {
            capabilityMode_=true;
            try {
                processResult_=setup::RunWmfElevatedWorker(setup::fs::path(wxString(argv[2]).ToStdWstring()));
            } catch(const std::exception&) { processResult_=1; }
            return true;
        }
#ifdef IYW_GPUI_SOURCE
        if (argc == 2 && wxString(argv[1]) == wxS("--verify-gpui-package")) {
            capabilityMode_ = true;
            try {
                setup::VerifyGpuiPackage();
                std::cout << IYW_GPUI_SOURCE << std::endl;
            } catch (const std::exception& error) {
                std::cerr << error.what() << std::endl;
                processResult_ = 1;
            }
            return true;
        }
#endif
        if(argc==2&&wxString(argv[1])==wxS("--capabilities")) {
            std::cout << "{\"protocol\":2,\"payload\":\"app_payload_zip\",\"target\":\"windows\",\"arch\":\"x86_64\","
#ifdef IYW_GPUI_SOURCE
#if __has_include("gpui-payload.generated.h")
                "\"gpui_pinned_payload\":1,"
#endif
                "\"gpui_source\":\"" IYW_GPUI_SOURCE "\",\"gpui_version\":\"" IYW_GPUI_VERSION "\",\"gpui_update_parent\":1,\"gpui_online\":1,"
#endif
                "\"runtime_branding\":1,\"nsis_targets\":[\"windows/x86_64\",\"windows/i686\"]}" << std::endl;
            capabilityMode_=true;
            return true;
        }
        if(argc==3&&wxString(argv[1])==wxS("--uninstall-root")) {
            try{setup::LoadInstalledBrand(setup::fs::path(wxString(argv[2]).ToStdWstring()));}
            catch(const std::exception& error){wxMessageBox(wxString::FromUTF8(error.what()),wxS("卸载未完成"),wxOK|wxICON_ERROR);return false;}
            if(wxMessageBox(BrandText(wxS("卸载原助理应用？会保留项目、会话、配置和运行环境。")),BrandText(wxS("卸载原助理")),wxYES_NO|wxNO_DEFAULT)!=wxYES)return false;
            try{setup::UninstallDirect(setup::fs::path(wxString(argv[2]).ToStdWstring()));wxMessageBox(BrandText(wxS("原助理应用已卸载，用户数据已保留。")),wxS("卸载完成"));}
            catch(const std::exception& error){wxMessageBox(wxString::FromUTF8(error.what()),wxS("卸载未完成"),wxOK|wxICON_ERROR);}
            return false;
        }
#endif
        return OpenWizard();
    }
private:
    bool OpenWizard() {
        try {
            auto request=ParseUpdateRequest(argc,argv);
#ifdef _WIN32
            if(request) {
                try {
                    request->destination=setup::ResolveInstallLocation(request->destination);
                    setup::RequirePlainPath(request->destination/"config/branding.json");
                } catch(const std::exception& error) {
                    if(!request->parentPid)throw;
                    setup::ReportUpdateFailure(*request,error.what());
                    return false;
                }
            }
#endif
            if(request)setup::LoadInstalledBrand(request->destination);
            SetAppName(BrandText(wxS("原助理安装向导")));
            SetAppDisplayName(BrandText(wxS("原助理安装向导")));
#ifdef _WIN32
            if (!CanStartInstallation(request)) return false;
            // 应用交接用原进程 PID 回执，静默更新也必须保留其原有调用方式。
            if (!request || (!request->parentPid && !request->silent)) {
                if (auto result = setup::ElevateInteractiveWizard()) {
                    capabilityMode_ = true;
                    processResult_ = *result;
                    return true;
                }
            }
#endif
            instance_=std::make_unique<wxSingleInstanceChecker>(wxString::FromUTF8(std::string("iyw-claw-setup-")+setup::Brand().id+"-")+wxGetUserId());
            if(instance_->IsAnotherRunning()) {
#ifdef _WIN32
                if(request&&request->parentPid)
                    setup::ReportUpdateFailure(*request,"安装向导已打开，请在原窗口继续操作或关闭后重试。");
#endif
                return false;
            }
            wxInitAllImageHandlers();
#ifdef _WIN32
            std::optional<setup::fs::path> resumeRoot;
            if (argc == 2 && wxString(argv[1]) == wxS("--resume-after-restart")) {
                const auto session = setup::LoadRestartSession();
                resumeRoot = session.destination;
                request = session.selection;
            }
            auto* window = new SetupWindow(std::move(request), resumeRoot);
#else
            auto* window = new SetupWindow(std::move(request));
#endif
            SetTopWindow(window);
            if (!window->StartsHidden()) window->Show();
            return true;
        } catch (const std::exception& error) {
            wxMessageBox(wxString::FromUTF8(error.what()), wxS("无法启动安装向导"), wxOK | wxICON_ERROR);
            return false;
        }
    }
};
wxIMPLEMENT_APP(InstallerApp);
