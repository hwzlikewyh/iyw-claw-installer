#include "release.h"
#ifdef _WIN32
#include "payload.h"
#endif
#ifdef IYW_GPUI_SOURCE
#include "gpui_download.h"
#endif
#include <array>
#include <algorithm>
#include <fstream>
#include <future>
#include <stdexcept>
namespace setup {
namespace {
constexpr unsigned MaxDownloadWorkers=3;
constexpr std::uint64_t ParallelThreshold=16*MiB;
struct ParallelDownload {
    const Release& release;FileWork& work;
    std::mutex mutex;
    std::chrono::steady_clock::time_point lastPublish=std::chrono::steady_clock::now();
};
void Sequential(const Release& release,FileWork& work){
    std::ofstream file(work.staging/"setup.part",std::ios::binary|std::ios::trunc);
    if(!file)throw std::runtime_error("无法创建下载缓存。");
    ReadHttps(release.url,[&](const char* bytes,std::size_t count){
        if(work.progress.phaseDone+count>release.size)throw std::runtime_error("下载大小超过发布记录。");
        file.write(bytes,static_cast<std::streamsize>(count));if(!file)throw std::runtime_error("写入安装包失败。");
        Advance(work,count);
    },work.job);
    file.flush();if(!file||work.progress.phaseDone!=release.size)throw std::runtime_error("安装包下载不完整。");
}
void Segment(ParallelDownload& download,unsigned index,std::uint64_t& received){
    const auto start=download.release.size*index/MaxDownloadWorkers;
    const auto end=download.release.size*(index+1)/MaxDownloadWorkers-1;
    std::fstream file(download.work.staging/"setup.part",std::ios::binary|std::ios::in|std::ios::out);
    if(!file)throw std::runtime_error("无法打开分段下载缓存。");
    file.seekp(static_cast<std::streamoff>(start));
    const auto ranged=ReadHttpsRange(download.release.url,{start,end},[&](const char* bytes,std::size_t count){
        if(received+count>end-start+1)throw std::runtime_error("分段内容超出预期。");
        file.write(bytes,static_cast<std::streamsize>(count));if(!file)throw std::runtime_error("分段写入失败。");
        received+=count;
        std::lock_guard<std::mutex> guard(download.mutex);download.work.progress.phaseDone+=count;
        const auto now=std::chrono::steady_clock::now();
        if(now-download.lastPublish>=std::chrono::milliseconds(100)){
            download.lastPublish=now;Advance(download.work,0);
        }
    },download.work.job);
    file.flush();if(!ranged||!file||received!=end-start+1)throw std::runtime_error("分段下载未完整返回。");
}
void Parallel(const Release& release,FileWork& work){
    {std::ofstream file(work.staging/"setup.part",std::ios::binary);if(!file)throw std::runtime_error("无法创建下载文件。");}
    fs::resize_file(work.staging/"setup.part",release.size);
    ParallelDownload download{release,work};std::array<std::future<void>,MaxDownloadWorkers> tasks;
    for(unsigned index=0;index<MaxDownloadWorkers;++index)tasks[index]=std::async(std::launch::async,[&,index]{
        std::uint64_t received=0;
        try{Segment(download,index,received);}
        catch(const std::exception& error){
            CheckCancel(work.job);
            {
                std::lock_guard<std::mutex> guard(download.mutex);
                work.progress.phaseDone-=received;
                work.progress.events.push_back("重试下载分段 "+std::to_string(index+1)+"："+error.what());
            }
            received=0;
            Segment(download,index,received);
        }
    });
    std::exception_ptr failure;
    for(auto& task:tasks){try{task.get();}catch(...){if(!failure)failure=std::current_exception();}}
    if(failure)std::rethrow_exception(failure);
    if(work.progress.phaseDone!=release.size)throw std::runtime_error("分段下载大小不匹配。");
    Advance(work,0);
}
void DownloadFromService(const Release& release,FileWork& work,const std::string& package){
    std::uint64_t probeBytes=0;
    bool completed=false;
    try{
        if(release.size>=ParallelThreshold&&ReadHttpsRange(release.url,{0,0},[&](const char*,std::size_t count){
            probeBytes+=count;if(probeBytes>1)throw std::runtime_error("分段探测响应异常。");
        },work.job)&&probeBytes==1){
            work.progress.detail+=" · 3 路并发";work.job.Publish(work.progress);
            Parallel(release,work);
            completed=true;
        }
    }catch(const std::exception& error){
        CheckCancel(work.job);
        work.progress.events.push_back(std::string("分段下载失败，改用顺序下载：")+error.what());
    }
    if(!completed){
        work.progress.phaseDone=0;
        work.progress.detail = "正在顺序下载" + package;work.job.Publish(work.progress);
        Sequential(release,work);
    }
}
}
void DownloadPackage(const Release& release,FileWork& work){
    BeginStage(work,Phase::Downloading);work.progress.phaseTotal=release.size;
    const std::string package = Brand().name + " " + release.version +
        (release.channel == "beta" ? " 测试版" : " 稳定版");
    work.progress.detail = "正在下载" + package;
    work.progress.events.push_back(work.progress.detail);
#ifdef IYW_GPUI_SOURCE
    if (IsGpuiPackage(release)) gpui::Download(release, work);
    else
#endif
        DownloadFromService(release,work,package);
    fs::rename(work.staging/"setup.part",work.staging/"setup.exe");
}

namespace {
void CheckCachePath(const fs::path& path) {
    if(!path.is_absolute())throw std::runtime_error("缓存位置无效。");
#ifdef _WIN32
    RequirePlainPath(path);
#else
    if(fs::is_symlink(path)||fs::is_symlink(path.parent_path()))
        throw std::runtime_error("缓存位置包含符号链接。");
#endif
}

fs::path PackagePath(const Release& release, FileWork& work) {
    try {
        const auto path=ApplicationCacheDirectory()/(release.sha256+".package");
        CheckCachePath(path);
        return path;
    } catch(const std::exception& error) {
        work.progress.events.push_back(std::string("本次无法使用应用缓存：")+error.what());
        return {};
    }
}

bool StageCachedPackage(const fs::path& source, const Release& release, FileWork& work) {
    if(source.empty())return false;
    std::error_code error;
    if(!fs::is_regular_file(fs::symlink_status(source,error))||error||fs::file_size(source,error)!=release.size||error)return false;
    try { CheckCachePath(source); }
    catch(const std::runtime_error& error) {
        work.progress.events.push_back(std::string("已跳过不可用的缓存：")+error.what());
        return false;
    }
    CheckCancel(work.job);
    work.progress.detail="正在读取已下载的安装包";
    work.job.Publish(work.progress);
    const auto staged=work.staging/"setup.exe";
    fs::copy_file(source,staged,fs::copy_options::none,error);
    if(error) {
        if(error==std::errc::no_space_on_device)throw std::runtime_error("暂存安装包空间不足。");
        if(error==std::errc::file_exists)throw std::runtime_error("暂存安装包已存在。请重新打开向导。");
        work.progress.events.push_back("缓存读取失败，跳过此文件。系统错误："+std::to_string(error.value()));
        fs::remove(staged);
        return false;
    }
    const auto stage=static_cast<unsigned>(StageIndex(Phase::Downloading));
    work.progress.reused[stage]=true;
    try { VerifyDownload(release,work); }
    catch(const PackageDigestMismatch&) {
        work.progress.reused[stage]=false;
        work.packageLock.reset();
        fs::remove(staged);
        work.progress.events.push_back("缓存内容与发布摘要不符，跳过该文件。");
        return false;
    }
    work.progress.events.push_back("已复用本地安装包，大小、SHA-256 与发布签名校验通过。");
    return true;
}

std::vector<fs::path> OtherPackages(const fs::path& target) {
    std::vector<fs::path> files;
    if(target.empty())return files;
    std::error_code error;
    for(fs::directory_iterator it(target.parent_path(),error),end;!error&&it!=end;it.increment(error)) {
        const auto& file=it->path();
        if(file==target||file.extension()!=".package")continue;
        const auto name=file.stem().u8string();
        if(name.size()!=64||name.find_first_not_of("0123456789abcdef")!=std::string::npos)continue;
        if(fs::is_regular_file(it->symlink_status(error)))files.push_back(file);
    }
    return files;
}

// 旧客户端以发布编号等信息命名。只检查同长度的候选文件，再按本次清单完整验签。
bool StageLegacyPackage(const std::pair<fs::path,fs::path>& paths, const Release& release, FileWork& work) {
    for(const auto& file:OtherPackages(paths.first))
        if(file!=paths.second&&StageCachedPackage(file,release,work))return true;
    return false;
}

void PrunePackages(const fs::path& target) {
    constexpr std::uint64_t limit=1024*MiB;
    std::uint64_t total=fs::file_size(target);
    std::vector<std::pair<fs::file_time_type,fs::path>> files;
    std::error_code error;
    for(const auto& path:OtherPackages(target)) {
        const auto modified=fs::last_write_time(path,error);
        if(!error)files.emplace_back(modified,path);
    }
    std::sort(files.rbegin(),files.rend());
    for(const auto& entry:files) {
        const auto& path=entry.second;
        const auto size=fs::file_size(path,error);
        if(error)continue;
        if(total<=limit&&size<=limit-total){total+=size;continue;}
        CheckCachePath(path);
        if(fs::is_regular_file(fs::symlink_status(path,error)))fs::remove(path,error);
    }
}

void SavePackage(const fs::path& target, FileWork& work) {
    if(target.empty())return;
    const auto temporary=target.parent_path()/(work.staging.filename().u8string()+".part");
    bool copied=false;
    try {
        CheckCachePath(target);
        fs::create_directories(target.parent_path());
        CheckCachePath(temporary);
        copied=fs::copy_file(work.staging/"setup.exe",temporary);
        if(!copied)throw std::runtime_error("无法写入缓存临时文件。");
        CheckCachePath(target);
        fs::rename(temporary,target);
        copied=false;
        work.progress.events.push_back("已保存校验通过的安装包，重试时可直接复用。");
        try {PrunePackages(target);}
        catch(const std::exception&) {work.progress.events.push_back("旧版缓存暂未清理，安装不受影响。");}
    } catch(const std::exception& error) {
        if(copied){std::error_code ignored;fs::remove(temporary,ignored);}
        work.progress.events.push_back(std::string("本次安装继续，未能保存下载缓存：")+error.what());
    }
}
}

void PreparePackage(const Release& release, FileWork& work, const UpdateRequest* request) {
    if(fs::space(work.staging).available<release.size+64*MiB)
        throw std::runtime_error("临时下载目录空间不足。");
    const auto supplied=request?request->packageCache:fs::path{};
    if(request&&(request->workerMode||release.url.empty())) {
        // 随附的 GPUI 包已在本地，校验原包即可，无需再向全局缓存写入一份。
        if(!StageCachedPackage(supplied,release,work))throw std::runtime_error("无法复核本地安装包，请重新解压后重试。");
        return;
    }
    const auto target=PackagePath(release,work);
    if(StageCachedPackage(target,release,work))return;
    bool found=supplied!=target&&StageCachedPackage(supplied,release,work);
    if(!found)found=StageLegacyPackage({target,supplied},release,work);
    if(!found) {
        // 交接时下载权限仍由主程序管理。缓存失效则交还主程序，不能擅自改用匿名请求。
        if(request&&!request->resumed)throw std::runtime_error("更新缓存已失效，请在应用内重新检查更新。");
        DownloadPackage(release,work);
        VerifyDownload(release,work);
    }
    SavePackage(target,work);
}
}
