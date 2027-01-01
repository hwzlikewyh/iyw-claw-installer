#ifndef _WIN32
#include "unix_support.h"
#include <pwd.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <fstream>
#include <cstdlib>
#include <stdexcept>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#else
#include <gnu/libc-version.h>
#endif
extern char** environ;
namespace setup {
namespace {
// 常驻向导接替环境修复后，应用按登记的绝对路径调用它；路径必须指向真实文件而不是链接。
fs::path CurrentExecutable(){
#ifdef __APPLE__
    std::uint32_t size=0;
    _NSGetExecutablePath(nullptr,&size);
    std::vector<char> buffer(static_cast<std::size_t>(size)+1);
    if(_NSGetExecutablePath(buffer.data(),&size)!=0)throw std::runtime_error("无法定位统一安装向导自身。");
    buffer[buffer.size()-1]='\0';
    std::error_code error;
    const auto resolved=fs::canonical(fs::path(buffer.data()),error);
    return error?fs::path(buffer.data()):resolved;
#else
    std::vector<char> buffer(4096);
    for(;;){
        const auto length=::readlink("/proc/self/exe",buffer.data(),buffer.size());
        if(length<0)throw std::runtime_error("无法定位统一安装向导自身。");
        if(static_cast<std::size_t>(length)<buffer.size())return fs::path(std::string(buffer.data(),static_cast<std::size_t>(length)));
        buffer.resize(buffer.size()*2);
    }
#endif
}
void WriteUnifiedMarker(const fs::path& markerPath){
    std::ofstream marker(markerPath,std::ios::binary|std::ios::trunc);
    if(!marker)throw std::runtime_error("无法保存统一安装向导版本标记。");
    marker<<"1\n";
}
#ifdef __APPLE__
// macOS 上向导只在应用包内运行；常驻副本保留完整应用包，入口指向包内可执行文件。
fs::path AppBundleOf(const fs::path& executable){
    for(auto directory=executable.parent_path();!directory.empty()&&directory!=directory.parent_path();
        directory=directory.parent_path()){
        if(directory.extension()==".app")return directory;
    }
    return {};
}
#endif
}
fs::path InstallUnifiedInstaller(const fs::path& root){
    const auto source=CurrentExecutable();
    if(!fs::is_regular_file(source))throw std::runtime_error("无法定位统一安装向导自身。");
    const auto directory=root/"installer";
    fs::create_directories(directory);
    const auto markerPath=directory/"unified-installer.v1";
    std::error_code error,ignored;
#ifdef __APPLE__
    const auto bundle=AppBundleOf(source);
    if(bundle.empty())throw std::runtime_error("无法定位安装向导应用包。");
    const auto destination=directory/bundle.filename();
    const auto resident=destination/"Contents/MacOS"/source.filename();
    if(fs::equivalent(source,resident,error)&&!error){WriteUnifiedMarker(markerPath);return resident;}
    const auto temporary=directory/(bundle.filename().string()+".new");
    const auto previous=directory/(bundle.filename().string()+".old");
    fs::remove_all(temporary,ignored);
    fs::copy(bundle,temporary,fs::copy_options::recursive|fs::copy_options::copy_symlinks,error);
    if(error){fs::remove_all(temporary,ignored);throw std::runtime_error("无法保存统一安装向导。");}
    // 先把旧副本挪开再切换；切换失败时恢复旧副本，修复入口始终指向可用向导。
    fs::remove_all(previous,ignored);
    const bool hadPrevious=fs::exists(destination,ignored);
    if(hadPrevious){
        fs::rename(destination,previous,error);
        if(error){fs::remove_all(temporary,ignored);throw std::runtime_error("无法替换统一安装向导。");}
    }
    fs::rename(temporary,destination,error);
    if(error){
        if(hadPrevious){std::error_code restore;fs::rename(previous,destination,restore);}
        fs::remove_all(temporary,ignored);throw std::runtime_error("无法保存统一安装向导。");
    }
    fs::remove_all(previous,ignored);
    // 拷贝不保证保留可执行位；常驻入口必须能直接运行。
    fs::permissions(resident,fs::perms::owner_all|fs::perms::group_read|fs::perms::group_exec|
        fs::perms::others_read|fs::perms::others_exec,error);
    if(error)throw std::runtime_error("无法设置统一安装向导权限。");
    WriteUnifiedMarker(markerPath);
    return resident;
#else
    const auto destination=directory/fs::u8path(setup::Brand().installerName);
    if(fs::equivalent(source,destination,error)&&!error){WriteUnifiedMarker(markerPath);return destination;}
    const auto temporary=destination.string()+".new";
    fs::copy_file(source,temporary,fs::copy_options::overwrite_existing,error);
    if(error){fs::remove(temporary,ignored);throw std::runtime_error("无法保存统一安装向导。");}
    fs::permissions(temporary,fs::perms::owner_all|fs::perms::group_read|fs::perms::group_exec|
        fs::perms::others_read|fs::perms::others_exec,error);
    if(error){fs::remove(temporary,ignored);throw std::runtime_error("无法设置统一安装向导权限。");}
    fs::rename(temporary,destination,error);
    if(error){fs::remove(temporary,ignored);throw std::runtime_error("无法保存统一安装向导。");}
    WriteUnifiedMarker(markerPath);
    return destination;
#endif
}
void LaunchExistingForUpdate(const fs::path&) {}
fs::path UserHome(){
    struct passwd user{},*result=nullptr;std::vector<char> buffer(16384);
    if(getpwuid_r(getuid(),&user,buffer.data(),buffer.size(),&result)||!result||!user.pw_dir)
        throw std::runtime_error("无法读取系统用户目录。");return fs::path(user.pw_dir);
}
fs::path ApplicationCacheDirectory() {
#ifdef __APPLE__
    const auto base = UserHome()/"Library/Caches";
#else
    const auto* xdg = std::getenv("XDG_CACHE_HOME");
    const auto base = xdg && fs::path(xdg).is_absolute() ? fs::path(xdg) : UserHome()/".cache";
#endif
    return base / Brand().identifier / "app-updates";
}
Platform CurrentPlatform(){
    struct utsname system{};if(uname(&system))throw std::runtime_error("无法读取系统架构。");
    std::string arch=system.machine;
#ifdef __APPLE__
    int arm=0;size_t bytes=sizeof(arm);sysctlbyname("hw.optional.arm64",&arm,&bytes,nullptr,0);
    if(arm)arch="arm64";
#endif
    arch=arch=="arm64"||arch=="aarch64"?"aarch64":arch=="x86_64"?"x86_64":"";
    if(arch.empty())throw std::runtime_error("此安装向导仅支持 x64 与 ARM64 系统。");
#ifdef __APPLE__
    return {"darwin",arch};
#else
    return {"linux",arch};
#endif
}
fs::path DefaultInstallRoot(){
#ifdef __APPLE__
    return UserHome()/"Applications";
#else
    return UserHome()/".local/share"/setup::Brand().product;
#endif
}
fs::path CreateStaging(){
    auto pattern=(fs::temp_directory_path()/"yuan-setup-XXXXXX").string();
    if(!mkdtemp(pattern.data()))throw std::runtime_error("无法创建安全安装缓存。");return fs::path(pattern);
}
fs::path AppExecutable(const fs::path& root){
#ifdef __APPLE__
    return root/fs::u8path(setup::Brand().name + ".app/Contents/MacOS/iyw-claw");
#else
    return root/"app/AppRun";
#endif
}
void CheckSystem(FileWork& work){
    if(geteuid()==0)throw std::runtime_error("请用普通用户运行安装向导，避免将运行环境安装到 root 账户。");
    const auto platform=CurrentPlatform();work.progress.checks.push_back("系统："+platform.target+" / "+platform.arch);
#ifdef __APPLE__
    const auto version=CurrentOSVersion();
    RequireMacOS("11.0");
    work.progress.checks.push_back(std::string("macOS ")+version+"：版本检查通过；系统自带 WKWebView。");
#else
    unsigned major=0,minor=0;sscanf(gnu_get_libc_version(),"%u.%u",&major,&minor);
    if(major<2||(major==2&&minor<35))throw std::runtime_error("Linux 需要 glibc 2.35+，请使用 Ubuntu 22.04+ / Debian 12+ 或兼容系统。");
    std::string missing;
    for(const auto* library:{"libgtk-3.so.0","libwebkit2gtk-4.1.so.0"}){
        void* handle=dlopen(library,RTLD_LAZY|RTLD_LOCAL);
        if(handle)dlclose(handle);else missing+=std::string(library)+" ";
    }
    if(!missing.empty())throw std::runtime_error("缺少 Linux 系统图形库："+missing+
        "。Ubuntu/Debian 请安装 libgtk-3-0、libwebkit2gtk-4.1-0 后重试。");
    work.progress.checks.push_back("glibc、GTK 3、WebKitGTK 4.1：检查通过。");
#endif
    work.job.Publish(work.progress);
}
void LaunchInstalled(const Snapshot& state,bool restoreSession){
    (void)restoreSession;
    if(state.phase!=Phase::Complete||!fs::is_regular_file(state.executable))throw std::runtime_error("安装尚未完成。");
#ifdef __APPLE__
    std::vector<std::string> words{"/usr/bin/open","-n",(state.destination/fs::u8path(setup::Brand().name + ".app")).string()};
#else
    std::vector<std::string> words{state.executable.string()};
#endif
    std::vector<char*> args;for(auto& word:words)args.push_back(word.data());args.push_back(nullptr);
    pid_t child=0;if(posix_spawn(&child,words[0].c_str(),nullptr,nullptr,args.data(),environ))throw std::runtime_error("无法启动" + Brand().name + "。");
    std::thread([child]{int code;while(waitpid(child,&code,0)<0&&errno==EINTR){}}).detach();
}
}
#endif
