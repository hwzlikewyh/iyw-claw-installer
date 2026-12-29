#include "release.h"
#ifdef _WIN32
#include "payload.h"
#endif
#include <fstream>
#include <future>
#include <array>
#include <set>
#include <stdexcept>
namespace setup {
namespace {
constexpr unsigned MaxComponentWorkers=2;
struct Queue{
    FileWork& work;std::vector<const PresetComponent*> pending;
    std::atomic<std::size_t> next{0};std::atomic<bool> failed{false};std::mutex mutex;
    std::chrono::steady_clock::time_point published=std::chrono::steady_clock::now();
};
fs::path Partial(const FileWork& work,const PresetComponent& component){return work.staging/("env-"+component.id+".part");}
fs::path Cached(const PresetComponent& component){return UserHome()/setup::Brand().userDirectory/"runtime/cache/downloads"/component.sha256/"artifact";}
void Fetch(Queue& queue,const PresetComponent& component){
    std::ofstream output(Partial(queue.work,component),std::ios::binary|std::ios::trunc);
    if(!output)throw std::runtime_error("无法创建预置组件下载缓存。");std::uint64_t done=0;
    const auto url=queue.work.componentURLs.at(component.id);
    if(url.empty())throw std::runtime_error("组件缺少下载地址："+component.id);
    ReadHttps(url,[&](const char* bytes,std::size_t count){
        if(queue.failed.load())throw std::runtime_error("预置环境下载已停止。");
        if(done+count>component.bytes)throw std::runtime_error("组件下载大小超出发布记录。");
        output.write(bytes,static_cast<std::streamsize>(count));if(!output)throw std::runtime_error("预置环境磁盘写入失败。");done+=count;
        std::lock_guard<std::mutex> guard(queue.mutex);queue.work.progress.phaseDone+=count;
        const auto now=std::chrono::steady_clock::now();
        if(now-queue.published>=std::chrono::milliseconds(100)){
            queue.published=now;queue.work.progress.detail="预置环境："+component.id+" · 最多 2 路下载";Advance(queue.work,0);
        }
    },queue.work.job);
    output.flush();if(!output||done!=component.bytes)throw std::runtime_error("组件下载未完成："+component.id);
}
bool CachedArtifact(const PresetComponent& component) {
    const auto target=Cached(component);
#ifdef _WIN32
    RequirePlainPath(target);
#endif
    return fs::is_regular_file(fs::symlink_status(target))&&fs::file_size(target)==component.bytes&&
        HashFile(target)==component.sha256;
}
void Activate(const fs::path& source,const PresetComponent& component){
    if(HashFile(source)!=component.sha256)throw std::runtime_error("预置组件摘要不匹配："+component.id);
    if(CachedArtifact(component)){fs::remove(source);return;}
    const auto target=Cached(component);
    fs::create_directories(target.parent_path());
    std::error_code error;fs::rename(source,target,error);
    if(!error)return;
    // 跨盘时先复制到目标目录并复核，再原子替换。下载失败不能动已有完整包。
    const auto temporary=target.parent_path()/("yuan-"+source.parent_path().filename().u8string()+"-"+component.id+".part");
    fs::copy_file(source,temporary);
    try {
        if(HashFile(temporary)!=component.sha256)throw std::runtime_error("预置组件复制校验失败："+component.id);
        fs::rename(temporary,target);
    } catch(...) {fs::remove(temporary,error);throw;}
    fs::remove(source,error);
}
void Worker(Queue& queue){
    while(!queue.failed.load()){
        const auto index=queue.next.fetch_add(1);if(index>=queue.pending.size())return;
        const auto& component=*queue.pending[index];
        try {
            Fetch(queue,component);
            Activate(Partial(queue.work,component),component);
            std::lock_guard<std::mutex> guard(queue.mutex);
            queue.work.progress.events.push_back("已校验并缓存预置组件："+component.id);
        } catch(...) {queue.failed.store(true);throw;}
    }
}
}
void PrefetchEnvironment(FileWork& work){
    CheckCancel(work.job);
    work.progress.detail="正在核对已安装的运行环境和本地缓存";
    work.job.Publish(work.progress);
    const auto missing=MissingPresetComponents(work);const std::set<std::string> selected(missing.begin(),missing.end());
    Queue queue{work,{}};std::uint64_t bytes=0;
    for(const auto& component:work.progress.presets){
        if(!selected.count(component.id))continue;
        if(component.optional||IsOptionalPreset(component.id))continue;
        if(CachedArtifact(component))continue;
        queue.pending.push_back(&component);bytes+=component.bytes;
    }
    if(queue.pending.empty()){
        work.progress.reused[static_cast<unsigned>(StageIndex(Phase::PresetDownload))]=true;
        work.progress.events.push_back("预置组件已安装或缓存完整，跳过环境下载。");return;
    }
    if(fs::space(work.staging).available<bytes+64*MiB)throw std::runtime_error("预置组件下载缓存空间不足。");
    BeginStage(work,Phase::PresetDownload);
    work.progress.transferring=true;
    work.progress.phaseTotal=bytes;
    work.progress.detail="正在下载 "+std::to_string(queue.pending.size())+" 个缺失或待更新的预置组件";work.job.Publish(work.progress);
    std::array<std::future<void>,MaxComponentWorkers> workers;
    for(auto& worker:workers)worker=std::async(std::launch::async,[&]{Worker(queue);});
    std::exception_ptr failure;for(auto& worker:workers){try{worker.get();}catch(...){if(!failure)failure=std::current_exception();}}
    if(failure)std::rethrow_exception(failure);
    work.progress.events.push_back("缺失组件下载完成并通过摘要校验；由环境助手串行解包安装。");
}
}
