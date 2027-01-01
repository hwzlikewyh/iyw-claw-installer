#include "payload.h"
#include "windows_support.h"
#include "command.h"
#include "env.h"
#include <fstream>
#include <algorithm>
#include <stdexcept>
namespace setup {
namespace {
bool RetainedOptional(const env::PreparedComponent& prepared) {
    // 升级允许沿用已经健康检查的可选组件。新制品及必需组件不能走这条路径。
    if (prepared.staged || !IsOptionalPreset(prepared.component.componentId)) return false;
    const auto current = env::LoadCurrent(env::Layout::Resolve());
    if (!current) return false;
    return std::any_of(current->components.begin(), current->components.end(), [&](const auto& installed) {
        return installed.componentId == prepared.component.componentId &&
            env::ToJson(installed) == env::ToJson(prepared.component);
    });
}

void ValidatePrepared(const setup::env::PreparedState& state, const std::string& transaction, FileWork& work) {
    if(state.transactionId!=transaction)throw std::runtime_error("环境事务编号不匹配。");
    if(state.pcVersion!=work.progress.version||state.target!="windows"||state.arch!="x86_64")
        throw std::runtime_error("准备的环境事务与应用版本不匹配。");
    for(const auto& expected:work.progress.presets) {
        const auto found=std::find_if(state.components.begin(),state.components.end(),
            [&](const setup::env::PreparedComponent& item){return item.component.componentId==expected.id;});
        if(found==state.components.end()) {
            if(!expected.optional&&!IsOptionalPreset(expected.id))
                throw std::runtime_error("环境事务缺少必需预置组件："+expected.id);
            continue;
        }
        const auto& actual=found->component;
        const bool identityMatches=actual.artifactId==expected.artifactId&&actual.artifactSha256==expected.sha256&&
            actual.version==expected.version&&actual.versionId==expected.versionId;
        if(!identityMatches&&!(expected.optional&&RetainedOptional(*found)))
            throw std::runtime_error("环境事务组件身份与所选计划不一致："+expected.id);
    }
}
}
void PrepareDirectEnvironment(const Release& release, FileWork& work, bool beforeExit) {
    if(!work.environmentTransaction.empty())return;
    BeginStage(work,beforeExit?Phase::PresetDownload:Phase::Environment);
    work.progress.logPath=work.staging/"environment-prepare.log";
    work.progress.detail="快速核对已有环境，只准备缺失或变更组件";work.job.Publish(work.progress);
    std::string transaction,error;
    if(!RunEnvironment(work,[&]{return setup::env::Prepare(release.version);},transaction,error))
        throw std::runtime_error("运行环境准备失败："+error+"。详见本次安装目录中的 environment-prepare.log。");
    if(transaction.size()!=32||transaction.find_first_not_of("0123456789abcdef")!=std::string::npos)
        throw std::runtime_error("环境事务编号无效。");
    const auto layout=setup::env::Layout::Resolve();
    ValidatePrepared(setup::env::ReadPrepared(layout,transaction),transaction,work);
    work.environmentTransaction=transaction;
    if(work.deployment.empty()) {
        const auto directory=work.progress.destination/"staging"/("direct-"+work.staging.filename().u8string());
        RequirePlainPath(directory);fs::create_directories(directory);work.deployment=directory;
        WriteDeploymentSelection(release,work,true);
    }
    // 这里只准备不可变组件；应用退出、旧事务恢复后才写全局安装事务。
}
}