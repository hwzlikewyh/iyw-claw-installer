#ifdef _WIN32
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <shobjidl_core.h>
#endif
#include "window.h"
#include "release.h"
#include "env.h"
#include <wx/app.h>
#include <wx/image.h>
#include <wx/msgdlg.h>
#include <wx/snglinst.h>
#include <wx/utils.h>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
#include <iostream>
#ifdef _WIN32
#include "payload_elevation.h"
#include "install_location.h"
#include "command.h"
#include "win7_restart.h"
#endif

namespace {
// environment 标记表示本向导能自行承担运行环境事务；随包向导必须具备。
// 各平台都要能查询：macOS 与 Linux 的随包向导在暂存时由发布流水线核对。
std::string Capabilities() {
#ifdef _WIN32
    return R"({"protocol":2,"payload":"app_payload_zip","target":"windows","arch":"x86_64","runtime_branding":1,"environment":1,"nsis_targets":["windows/x86_64","windows/i686"]})";
#elif defined(__APPLE__)
    return R"({"protocol":2,"payload":"app_payload_zip","target":"macos","arch":"universal","environment":1})";
#else
#if defined(__x86_64__)
    const auto* arch = "x86_64";
#elif defined(__aarch64__)
    const auto* arch = "aarch64";
#else
    const auto* arch = "unknown";
#endif
    return std::string(R"({"protocol":2,"payload":"app_payload_zip","target":"linux","arch":")") + arch + R"(","environment":1})";
#endif
}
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
    return request;
}
void PrepareUpdate(setup::UpdateRequest& request) {
    std::string error;
    if (!setup::ValidateRequestedRelease(request.release, error)) throw std::runtime_error(error);
    if (request.destination.empty() || !request.destination.is_absolute() ||
        !setup::fs::is_regular_file(request.packageCache))
        throw std::runtime_error("统一更新缓存或安装目录无效。");
#ifdef _WIN32
    request.destination = setup::ResolveInstallLocation(request.destination);
    setup::RequirePlainPath(request.destination/"config/branding.json");
#endif
    setup::LoadInstalledBrand(request.destination);
}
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
        if(argc==3&&wxString(argv[1])==wxS("--uninstall-root")) {
            try{setup::LoadInstalledBrand(setup::fs::path(wxString(argv[2]).ToStdWstring()));}
            catch(const std::exception& error){wxMessageBox(wxString::FromUTF8(error.what()),wxS("卸载未完成"),wxOK|wxICON_ERROR);return false;}
            if(wxMessageBox(BrandText(wxS("卸载原助理应用？会保留项目、会话、配置和运行环境。")),BrandText(wxS("卸载原助理")),wxYES_NO|wxNO_DEFAULT)!=wxYES)return false;
            try{setup::UninstallDirect(setup::fs::path(wxString(argv[2]).ToStdWstring()));wxMessageBox(BrandText(wxS("原助理应用已卸载，用户数据已保留。")),wxS("卸载完成"));}
            catch(const std::exception& error){wxMessageBox(wxString::FromUTF8(error.what()),wxS("卸载未完成"),wxOK|wxICON_ERROR);}
            return false;
        }
#endif
        if(argc==2&&wxString(argv[1])==wxS("--capabilities")) {
            std::cout << Capabilities() << std::endl;
            capabilityMode_=true;
            return true;
        }
        // 运行环境事务由向导自身承担；命中子命令时不进入图形界面。
        {
            std::vector<std::string> arguments;
            for (int index = 1; index < argc; ++index) {
#ifdef _WIN32
                arguments.emplace_back(wxString(argv[index]).ToUTF8().data());
#else
                arguments.emplace_back(argv[index]);
#endif
            }
            if (const auto code = setup::env::RunCli(arguments)) {
                capabilityMode_ = true;
                processResult_ = *code;
                return true;
            }
        }
        return OpenWizard();
    }
private:
    bool OpenWizard() {
        std::optional<setup::UpdateRequest> request;
        try {
            request = ParseUpdateRequest(argc, argv);
            if (request) PrepareUpdate(*request);
            SetAppName(BrandText(wxS("原助理安装向导")));
            SetAppDisplayName(BrandText(wxS("原助理安装向导")));
#ifdef _WIN32
            setup::CurrentPlatform();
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
                if (request && request->parentPid)
                    throw std::runtime_error("安装向导已打开，请在原窗口继续操作或关闭后重试。");
                return false;
            }
            wxInitAllImageHandlers();
            std::optional<setup::fs::path> resumeRoot;
#ifdef _WIN32
            if (argc == 2 && wxString(argv[1]) == wxS("--resume-after-restart")) {
                const auto session = setup::LoadRestartSession();
                resumeRoot = session.destination;
                request = session.selection;
            }
#endif
            auto* window = new SetupWindow(request, resumeRoot);
            SetTopWindow(window);
            if (!window->ShouldStayHidden()) window->Show();
            return true;
        } catch (const std::exception& error) {
#ifdef _WIN32
            if (request && request->parentPid) {
                setup::ReportUpdateFailure(*request, error.what());
                return false;
            }
#endif
            if (!request || !request->silent)
                wxMessageBox(wxString::FromUTF8(error.what()), wxS("无法启动安装向导"), wxOK | wxICON_ERROR);
            return false;
        }
    }
};
wxIMPLEMENT_APP(InstallerApp);
