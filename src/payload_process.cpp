#include "payload.h"
#include "windows_support.h"
#include <tlhelp32.h>
#include <algorithm>
#include <map>
#include <stdexcept>
#include <string_view>
namespace setup {
namespace {
constexpr DWORD AppExitTimeoutMs = 60000;
std::vector<char> UserToken(HANDLE process) {
    HANDLE raw=nullptr;if(!OpenProcessToken(process,TOKEN_QUERY,&raw))throw std::runtime_error("无法核对应用进程所属用户。");
    Handle token(raw);DWORD size=0;GetTokenInformation(token.get(),TokenUser,nullptr,0,&size);
    std::vector<char> bytes(size);
    if(!size||!GetTokenInformation(token.get(),TokenUser,bytes.data(),size,&size))throw std::runtime_error("无法核对进程身份。");
    return bytes;
}
bool SameUser(HANDLE process) {
    const auto current=UserToken(GetCurrentProcess()),other=UserToken(process);
    return EqualSid(reinterpret_cast<const TOKEN_USER*>(current.data())->User.Sid,reinterpret_cast<const TOKEN_USER*>(other.data())->User.Sid)!=FALSE;
}
BOOL CALLBACK CloseWindowForProcess(HWND window,LPARAM processId) {
    DWORD owner=0;GetWindowThreadProcessId(window,&owner);
    if(owner==static_cast<DWORD>(processId))PostMessageW(window,WM_CLOSE,0,0);
    return TRUE;
}
bool UnderDirectory(const std::wstring& path,const std::wstring& prefix) {
    return path.size()>prefix.size()&&CompareStringOrdinal(path.data(),static_cast<int>(prefix.size()),prefix.data(),static_cast<int>(prefix.size()),TRUE)==CSTR_EQUAL;
}
enum class Role { Desktop, Workspace, LegacyServer, Other };
Role InstalledRole(const fs::path& executable,const fs::path& app) {
    const auto name=executable.filename();
    const bool desktop=_wcsicmp(name.c_str(),L"iyw-claw.exe")==0 || _wcsicmp(name.c_str(),L"iyw-gpui-desktop.exe")==0;
    if(!desktop&&_wcsicmp(name.c_str(),L"iyw-claw-server.exe")!=0)return Role::Other;
    // 旧快捷方式可能使用目录别名，只认实际 app 目录直属的应用程序。
    std::error_code error;
    if(!fs::equivalent(executable.parent_path(),app,error))return Role::Other;
    if(!desktop)return Role::LegacyServer;
    return _wcsicmp(name.c_str(),L"iyw-gpui-desktop.exe")==0?Role::Workspace:Role::Desktop;
}
struct Process {
    DWORD id=0,parent=0;
    Handle handle;
    FILETIME created{};
    bool selected=false;
    Role role=Role::Other;
    fs::path executable;
};
std::vector<Process> FindProcesses(const fs::path& root) {
    const auto app=fs::weakly_canonical(root/"app");
    const auto appPrefix=app.wstring()+L"\\";
    const auto runtimePrefix=(UserHome()/Brand().userDirectory/"runtime").wstring()+L"\\";
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0));
    if(snapshot.get()==INVALID_HANDLE_VALUE)throw std::runtime_error("无法枚举应用进程。");
    PROCESSENTRY32W entry{};entry.dwSize=sizeof(entry);std::vector<Process> targets;
    if(!Process32FirstW(snapshot.get(),&entry))throw std::runtime_error("无法读取进程列表。");
    do {
        if(entry.th32ProcessID==GetCurrentProcessId())continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,entry.th32ProcessID));
        if(!process)continue;
        wchar_t path[32768]{};DWORD size=32768;
        if(!QueryFullProcessImageNameW(process.get(),0,path,&size))continue;
        const fs::path executable(path);
        const auto role=InstalledRole(executable,app);
        const bool owned=role!=Role::Other||UnderDirectory(executable.native(),appPrefix);
        if(!owned&&!UnderDirectory(executable.native(),runtimePrefix))continue;
        if(!SameUser(process.get())) {
            if(owned)throw std::runtime_error("其他用户正在运行此目录中的应用，请先退出。");
            continue;
        }
        FILETIME created{},exit{},kernel{},user{};
        if(!GetProcessTimes(process.get(),&created,&exit,&kernel,&user))throw std::runtime_error("无法确认应用进程创建时间。");
        targets.push_back({entry.th32ProcessID,entry.th32ParentProcessID,std::move(process),created,owned,role,executable});
    } while(Process32NextW(snapshot.get(),&entry));
    if(GetLastError()!=ERROR_NO_MORE_FILES)throw std::runtime_error("应用进程枚举未完成。");
    return targets;
}
void SelectChildren(std::vector<Process>& targets) {
    std::map<DWORD,Process*> byId;for(auto& target:targets)byId.emplace(target.id,&target);
    bool changed=true;
    while(changed) {
        changed=false;
        for(auto& child:targets) {
            const auto found=byId.find(child.parent);
            if(child.selected||found==byId.end()||!found->second->selected)continue;
            if(CompareFileTime(&child.created,&found->second->created)<0)continue;
            child.selected=true;changed=true;
        }
    }
}
std::string ProcessLabel(const Process& process) {
    return process.executable.filename().u8string()+"（PID "+std::to_string(process.id)+"）";
}
bool Exited(const Process& process,DWORD timeout=0) {
    const auto result=WaitForSingleObject(process.handle.get(),timeout);
    if(result==WAIT_OBJECT_0)return true;
    if(result==WAIT_TIMEOUT)return false;
    throw std::runtime_error("无法确认进程的退出状态："+ProcessLabel(process));
}
#ifdef IYW_GPUI_SOURCE
struct WorkspaceSearch {
    DWORD pid;
    std::wstring prefix;
    HWND window=nullptr;
};
// 与工作台 WorkspaceInstance::window_ready 使用同一品牌和端口标记。
int CALLBACK CheckWorkspaceMarker(HWND window,LPWSTR name,HANDLE value,ULONG_PTR data) {
    if(IS_INTRESOURCE(name)||value!=reinterpret_cast<HANDLE>(1))return TRUE;
    auto& search=*reinterpret_cast<WorkspaceSearch*>(data);
    const std::wstring_view key(name);
    if(key.substr(0,search.prefix.size())!=search.prefix)return TRUE;
    const auto port=key.substr(search.prefix.size());
    constexpr std::wstring_view maxPort=L"65535";
    if(port.empty()||port.size()>maxPort.size()||port.find_first_not_of(L"0123456789")!=port.npos||
        (port.size()>1&&port.front()==L'0')||(port.size()==maxPort.size()&&port>maxPort))return TRUE;
    search.window=window;
    return FALSE;
}
BOOL CALLBACK FindWorkspace(HWND window,LPARAM data) {
    auto& search=*reinterpret_cast<WorkspaceSearch*>(data);
    DWORD owner=0;
    GetWindowThreadProcessId(window,&owner);
    if(owner==search.pid)EnumPropsExW(window,CheckWorkspaceMarker,data);
    return search.window==nullptr;
}
void RequestWorkspaceExit(Process& process,FileWork& work) {
    auto& events=work.progress.events;
    const auto label=ProcessLabel(process);
    WorkspaceSearch search{process.id,L"Local\\"+Brand().identifierW+L".gpui.workspace."};
    EnumWindows(FindWorkspace,reinterpret_cast<LPARAM>(&search));
    if(Exited(process))return;
    if(!search.window) {
        // 同一可执行文件也运行预览等子任务，先等主窗口和后台退出后再等它们。
        process.role=Role::Other;
        events.push_back("未找到工作台主窗口标记，等待进程自行退出："+label);
        return;
    }
    const auto binary=work.progress.destination/"app/iyw-gpui-desktop.exe";
    RequirePlainPath(binary);
    const auto lock=OpenLocked(binary);
    if(!fs::equivalent(process.executable,binary))throw std::runtime_error("工作台程序路径已变化："+label);
    VerifySignature(binary);
    if(Exited(process))return;
    DWORD owner=0;
    const DWORD tid=GetWindowThreadProcessId(search.window,&owner);
    Handle thread(OpenThread(THREAD_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,tid));
    const auto window=search.window;
    search.window=nullptr;
    EnumPropsExW(window,CheckWorkspaceMarker,reinterpret_cast<LPARAM>(&search));
    if(!thread||owner!=process.id||GetProcessIdOfThread(thread.get())!=process.id||!search.window||
        GetWindowThreadProcessId(window,&owner)!=tid||owner!=process.id||
        WaitForSingleObject(thread.get(),0)!=WAIT_TIMEOUT||Exited(process))return;
    // GPUI 的退出操作由主线程结束消息循环并执行 on_quit。WM_CLOSE 只会隐藏主窗。
    const bool visible=IsWindowVisible(window)!=FALSE;
    if(!PostThreadMessageW(tid,WM_QUIT,0,0)) {
        const auto reason=GetLastError();
        if(Exited(process))return;
        events.push_back("工作台退出请求失败，系统错误="+std::to_string(reason));
        throw std::runtime_error("应用仍在运行："+label);
    }
    events.push_back((visible?"已请求可见工作台正常退出：":"已请求隐藏工作台正常退出：")+label);
}
struct AttachedConsole {
    ~AttachedConsole() {
        SetConsoleCtrlHandler(nullptr,FALSE);
        FreeConsole();
    }
};
void RequestServerExit(const Process& process,ULONGLONG deadline,FileWork& work) {
    const auto& root=work.progress.destination;
    const auto app=root/"app";
    const auto server=app/"iyw-claw-server.exe";
    RequirePlainPath(server);
    if(!fs::is_regular_file(app/"iyw-gpui-desktop.exe")||!fs::equivalent(process.executable,server))
        throw std::runtime_error("未识别为当前安装的旧版 GPUI 后台");
    const auto lock=OpenLocked(server);
    VerifySignature(server);
    if(Exited(process))return;
    // 向导是无控制台的 GUI 程序。已附加控制台时直接失败，不能分离调用者的控制台。
    if(!AttachConsole(process.id))throw std::runtime_error("无法连接旧版后台控制台，系统错误="+std::to_string(GetLastError()));
    AttachedConsole attached;
    if(!SetConsoleCtrlHandler(nullptr,TRUE))throw std::runtime_error("无法设置向导控制台处理方式");
    // Ctrl+C 只支持整个控制台。除向导和原进程外有任何成员时都不能发送。
    constexpr DWORD memberCount=2;
    DWORD members[memberCount]{};
    const auto self=GetCurrentProcessId();
    if(GetConsoleProcessList(members,memberCount)!=memberCount ||
        !((members[0]==self&&members[1]==process.id)||(members[1]==self&&members[0]==process.id)))
        throw std::runtime_error("旧版后台没有独占控制台");
    const auto now=GetTickCount64();
    if(now>=deadline||Exited(process))return;
    if(!GenerateConsoleCtrlEvent(CTRL_C_EVENT,0))throw std::runtime_error("系统错误="+std::to_string(GetLastError()));
    work.progress.events.push_back("已请求旧版 GPUI 后台正常退出");
    // 控制事件异步分发，等待期间让向导持续忽略自身收到的信号。
    Exited(process,static_cast<DWORD>(deadline-now));
}
#endif
void WaitForExit(const Process& process,ULONGLONG deadline,FileWork& work) {
    if(Exited(process))return;
    auto& progress=work.progress;
    const auto label=ProcessLabel(process);
    const bool server=process.role==Role::LegacyServer;
    progress.detail="正在等待相关进程退出";
    if(server)progress.detail="正在退出旧版后台";
    const bool desktop=process.role==Role::Desktop||process.role==Role::Workspace;
    if(desktop)progress.detail="正在等待应用退出";
    progress.events.push_back(progress.detail+"："+label);
    Advance(work,0);
#ifdef IYW_GPUI_SOURCE
    if(server&&!work.silentUpdate) {
        try { RequestServerExit(process,deadline,work); }
        catch(const std::exception& error) {
            progress.events.push_back(std::string("未自动退出旧版后台：")+error.what());
            if(!Exited(process))throw std::runtime_error("旧版后台仍在运行："+label);
        }
    }
#endif
    const auto now=GetTickCount64();
    if(Exited(process,now<deadline?static_cast<DWORD>(deadline-now):0))return;
    if(server)throw std::runtime_error("旧版后台仍在运行："+label);
    if(desktop)throw std::runtime_error("应用仍在运行："+label);
    throw std::runtime_error("相关进程仍在运行："+label);
}
}
void StopInstalledProcesses(FileWork& work) {
    const auto& root=work.progress.destination;
    auto targets=FindProcesses(root);
    SelectChildren(targets);
    for(auto& process:targets) {
        if(!process.selected||process.role==Role::LegacyServer||Exited(process))continue;
        if(process.role==Role::Workspace) {
#ifdef IYW_GPUI_SOURCE
            if(!work.silentUpdate)RequestWorkspaceExit(process,work);
#endif
            continue;
        }
        EnumWindows(CloseWindowForProcess,process.id);
    }
    // 先让用户界面退出，再通知独立后台，最后等待随后台回收的工具进程。
    std::stable_sort(targets.begin(),targets.end(),[](const Process& a,const Process& b){return a.role<b.role;});
    const auto deadline=GetTickCount64()+AppExitTimeoutMs;
    for(const auto& process:targets)if(process.selected)WaitForExit(process,deadline,work);
    for(const auto& process:FindProcesses(root))if(process.selected&&!Exited(process))
        throw std::runtime_error("应用进程重新启动："+ProcessLabel(process));
    work.progress.detail=StageName(work.progress.stage);
    Advance(work,0);
}
namespace {
Handle UpdateParent(const UpdateRequest& request) {
    Handle parent(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION|SYNCHRONIZE,FALSE,request.parentPid));
    if(!parent||!SameUser(parent.get()))throw std::runtime_error("更新调用方身份无效。");
    wchar_t path[32768]{};DWORD size=32768;
    if(!QueryFullProcessImageNameW(parent.get(),0,path,&size))
        throw std::runtime_error("更新调用方不是当前安装的应用。");
    const fs::path executable(path);
    const auto role=InstalledRole(executable,request.destination/"app");
#ifdef IYW_GPUI_SOURCE
    if(role!=Role::Desktop&&role!=Role::Workspace)
#else
    if(role!=Role::Desktop)
#endif
        throw std::runtime_error("更新调用方不是当前安装的应用。");
    VerifySignature(fs::path(path));RequirePlainPath(request.readyFile);
    if(request.readyFile.empty()||!request.readyFile.is_absolute())throw std::runtime_error("更新握手路径无效。");
    return parent;
}
}
void ReportUpdateFailure(const UpdateRequest& request, const std::string& detail) {
    try {
        auto parent = UpdateParent(request);
        if (WaitForSingleObject(parent.get(), 0) != WAIT_TIMEOUT) return;
        constexpr std::size_t MaxErrorBytes = 8192;
        const auto error = detail.size() <= MaxErrorBytes ? detail : "更新准备失败，请查看安装向导日志。";
        // 失败不写就绪 pid，避免旧客户端将错误回执误认成可以退出。
        WriteDurableJSON(request.readyFile, {{"error_pid", GetCurrentProcessId()}, {"protocol", 2}, {"error", error}});
    } catch (const std::exception&) { }
}
void AwaitUpdateParent(const UpdateRequest& request) {
    auto parent = UpdateParent(request);
    WriteDurableJSON(request.readyFile,{{"pid",GetCurrentProcessId()},{"protocol",2}});
    const auto wait = WaitForSingleObject(parent.get(), AppExitTimeoutMs);
    if (wait == WAIT_OBJECT_0) return;
    if (wait != WAIT_TIMEOUT) throw std::runtime_error("无法确认旧版本的退出状态。");
    throw std::runtime_error("等待应用退出超时，更新未开始。请保存任务并从应用菜单退出，然后重试。");
}
}
