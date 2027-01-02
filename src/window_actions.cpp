#include "window.h"
#include "release.h"
#include "diagnostics.h"
#include "update_retry.h"
#include "existing_install.h"
#ifndef _WIN32
#include "unix_support.h"
#endif
#include <wx/clipbrd.h>
#include <wx/dataobj.h>
#include <wx/filename.h>
#include <wx/dirdlg.h>
#include <wx/msgdlg.h>
#include <wx/utils.h>
#ifdef _WIN32
#include "install_location.h"
#endif
#include <utility>

namespace {
constexpr int ProgressRefreshMs = 100;
bool HasInstalledApplication(const setup::fs::path& folder) {
#ifdef _WIN32
    return !setup::NormalizeExistingInstallRoot(folder).empty();
#else
    std::error_code error;
    return setup::fs::is_regular_file(setup::AppExecutable(folder), error);
#endif
}
wxString ToText(const std::string& value) { return wxString::FromUTF8(value); }
}
void SetupWindow::CheckExistingInstallation() {
#ifdef _WIN32
    resolvedLocation_.clear();
    try {
        const auto selected = setup::fs::u8path(path_->GetValue().ToUTF8().data());
        installedVersion_ = wxString::FromUTF8(setup::ExistingInstallVersion(selected));
        if(!updateRequest_&&selected.is_absolute()) {
            const auto root=setup::SelectedInstallRoot(selected);
            const auto target=setup::ResolveInstallLocation(root);
            if(_wcsicmp(target.c_str(),root.c_str())!=0)resolvedLocation_=target;
        }
    } catch (const std::exception&) { installedVersion_.clear(); }
    if(resolvedLocation_.empty())path_->UnsetToolTip();
    else path_->SetToolTip(ToText(resolvedLocation_.u8string()));
    if (!installedVersion_.empty() && !updateRequest_) configuring_ = true;
#endif
    if (close_) UpdateControls();
}
void SetupWindow::Browse() {
    wxDirDialog dialog(this, BrandText(wxS("选择原助理安装位置")), path_->GetValue(), wxDD_DEFAULT_STYLE);
    if (dialog.ShowModal() == wxID_OK) {
        auto selected = dialog.GetPath();
#ifdef _WIN32
        selected = wxString(setup::SelectedInstallRoot(setup::fs::path(selected.ToStdWstring())).wstring());
#endif
        path_->SetValue(selected); path_->SetInsertionPoint(0);
    }
}
void SetupWindow::ToggleDiagnostics() {
    const bool show = !diagnosticText_->IsShown();
    if (show) {
        diagnosticText_->SetBackgroundColour(ui::Ground);
        diagnosticText_->SetForegroundColour(ui::Ink);
        diagnosticText_->ChangeValue(ToText(setup::diagnostics::Report(snapshot_)));
        diagnosticText_->SetInsertionPoint(0);
    }
    diagnosticText_->Show(show);
    details_->SetLabel(show ? wxS("收起详情") : wxS("查看详情"));
    if (show) diagnosticText_->SetFocus();
    pageDirty_ = true; canvas_->Refresh();
}
void SetupWindow::OpenLog() {
    const auto path = ToText(snapshot_.logPath.u8string());
    if (wxFileExists(path) && wxLaunchDefaultApplication(path)) return;
    logs_->SetLabel(wxS("日志不可用"));
    if (!diagnosticText_->IsShown()) ToggleDiagnostics();
}
void SetupWindow::CopyDiagnostics() {
    auto report = ToText(setup::diagnostics::Report(snapshot_));
    try { report.Replace(ToText(setup::UserHome().u8string()), wxS("%USERPROFILE%")); }
    catch (const std::exception&) { }
    if (!wxTheClipboard->Open()) { copy_->SetLabel(wxS("复制失败，请重试")); return; }
    const bool copied = wxTheClipboard->SetData(new wxTextDataObject(report));
    wxTheClipboard->Flush(); wxTheClipboard->Close();
    copy_->SetLabel(copied ? wxS("已复制诊断信息") : wxS("复制失败，请重试"));
}
void SetupWindow::StartInstall() {
    try {
        auto folder = setup::fs::u8path(path_->GetValue().ToUTF8().data());
#ifdef _WIN32
        if(!updateRequest_) {
            const auto selected=setup::SelectedInstallRoot(folder);
            folder=setup::ResolveInstallLocation(selected);
            const auto& expected=resolvedLocation_.empty()?selected:resolvedLocation_;
            if(_wcsicmp(folder.c_str(),expected.c_str())!=0) {
                inlineMessage_=wxS("链接目标已改变，请确认实际位置后重试。");
                CheckExistingInstallation();return;
            }
        }
        // 保留用户选择的入口，重试时仍与首次确认的实际目录比对。
        if(updateRequest_)path_->ChangeValue(ToText(folder.u8string()));
#endif
        if (folder.empty() || !folder.is_absolute()) {
            if (waitingForParent_) { FailHandoff("统一更新的安装位置无效。"); return; }
            inlineMessage_=BrandText(wxS("请选择完整的文件夹路径，例如 D:\\原助理。"));canvas_->Refresh();
            path_->SetFocus(); return;
        }
        if (!updateMode_ && !updateRequest_ && !resumed_ && HasInstalledApplication(folder)) {
            updateMode_ = true;
            SetTitle(wxString::FromUTF8(setup::Brand().name) + wxS(" · 更新"));
        }
        inlineMessage_.clear();closing_=false;
        updateProgress_.Reset(updateRequest_ ? updateRequest_->displayStart / 100.0 : 0); updateCompletedAt_.reset();
        started_ = std::chrono::steady_clock::now(); liveSeconds_ = 0; cancelling_ = false;
        tipStartedSeconds_ = motionSeconds_;
        if (updateRequest_) {
            updateRequest_->destination = folder;
            job_.Start(*updateRequest_);
        } else {
            job_.Start(folder);
        }
        snapshot_ = job_.Read(); UpdateControls();
        WakeMotion();
        timer_.Start(ProgressRefreshMs);
    } catch (const std::exception& error) {
        if (waitingForParent_) { FailHandoff(error.what()); return; }
        inlineMessage_=ToText(error.what());
        if (updateMode_) {
            snapshot_.phase = setup::Phase::Failed;
            snapshot_.detail = error.what();
            silentUpdate_ = false;
            Show(); UpdateControls();
        }
        canvas_->Refresh();
    }
}
void SetupWindow::OnPrimary() {
    if (Running()) return;
    if (snapshot_.phase == setup::Phase::RestartRequired) { OfferRestart(); return; }
    if (updateMode_ && snapshot_.phase != setup::Phase::Complete) {
        if (updateRequest_) updateRequest_ = setup::ManualUpdateRetry(*updateRequest_);
        if (diagnosticText_->IsShown()) ToggleDiagnostics();
        copy_->SetLabel(wxS("复制诊断信息"));
        silentUpdate_ = false; StartInstall(); return;
    }
    if (snapshot_.phase == setup::Phase::Complete) {
        try {
            auto launch = snapshot_;
            if (launch.executable.empty())
                launch.executable = launch.destination / "app/iyw-claw.exe";
            setup::LaunchInstalled(launch, updateRequest_ && !updateRequest_->resumedFresh);
            Close();
        }
        catch (const std::exception& error) { inlineMessage_=ToText(error.what());UpdateControls();canvas_->Refresh(); }
        return;
    }
    if (snapshot_.phase != setup::Phase::Ready || !configuring_) {
        if (updateRequest_ && (snapshot_.phase == setup::Phase::Failed ||
            snapshot_.phase == setup::Phase::Cancelled)) {
            updateRequest_ = setup::ManualUpdateRetry(*updateRequest_);
            silentUpdate_ = false;
        }
        snapshot_ = {}; cancelling_ = false; configuring_ = true; inlineMessage_.clear();
        BeginTransition();
        UpdateControls(); path_->SetInsertionPoint(0); primary_->SetFocus(); return;
    }
    StartInstall();
}
void SetupWindow::OnSecondary() {
    if (Running()) {
        snapshot_=job_.Read();
        if (!snapshot_.cancellable) {inlineMessage_=wxS("正在部署应用与运行环境，请稍候。");UpdateControls();return;}
        cancelling_ = true; job_.Cancel(); UpdateControls();
    } else if (snapshot_.phase == setup::Phase::Ready && configuring_) {
        configuring_ = false; BeginTransition(); UpdateControls(); primary_->SetFocus();
    } else Close();
}
void SetupWindow::FailHandoff(const std::string& detail) {
    timer_.Stop(); job_.Join();
#ifdef _WIN32
    setup::ReportUpdateFailure(*updateRequest_, detail);
#endif
    Destroy();
}
bool SetupWindow::AwaitDesktopExit() {
    if (!waitingForParent_) return false;
    if (!snapshot_.parentExited && snapshot_.phase != setup::Phase::RestartRequired) {
        if (!Running()) FailHandoff(snapshot_.detail);
        return true;
    }
    waitingForParent_ = false;
    if (silentUpdate_ || snapshot_.phase == setup::Phase::Complete ||
        snapshot_.phase == setup::Phase::RestartRequired) return false;
    // 缓存和校验可能已在后台完成，第一帧直接对齐当前工作量。
    updateProgress_.CatchUp();
    Show(); Raise(); WakeMotion();
    return false;
}
void SetupWindow::Tick(wxTimerEvent&) {
    const auto before = snapshot_.phase;
    snapshot_ = job_.Read();
    if (updateMode_) updateProgress_.Observe(snapshot_);
    if (snapshot_.phase != before) UpdateControls();
    if (AwaitDesktopExit()) return;
    liveSeconds_ = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    if (AwaitUpdateCompletion()) return;
    if (!Running()) {
        timer_.Stop(); job_.Join(); cancelling_ = false;
        if (snapshot_.phase == setup::Phase::RestartRequired) {
            silentUpdate_ = false; closing_ = false; Show(); Raise(); UpdateControls();
            OfferRestart(); return;
        }
        if (closing_) { Close(); return; }
        if ((updateMode_ || resumed_) && snapshot_.phase == setup::Phase::Complete) {
            if (snapshot_.parentExited) Hide();
            try { setup::LaunchInstalled(snapshot_, updateRequest_ && !updateRequest_->resumedFresh); Destroy(); return; }
            catch (const std::exception& error) {
                inlineMessage_ = ToText(error.what());
                silentUpdate_=false;
                UpdateControls(); Show();
            }
        } else if (silentUpdate_) {
            Destroy();
            return;
        }
        BeginTransition(); UpdateControls(); primary_->SetFocus();
    }
    canvas_->Refresh(false);
}
void SetupWindow::OfferRestart() {
#ifdef _WIN32
    const auto continuation = snapshot_.restartRegistered ? wxString(wxS("下次登录此账户时，向导会继续安装。")) :
        BrandText(wxS("未能登记自动续装。重启后请手动打开原助理安装向导。"));
    wxMessageDialog dialog(this, wxString::FromUTF8(snapshot_.detail) + wxS("\n\n") + continuation +
        wxS("\n立即重启前请先保存其他程序中的工作。"), BrandText(wxS("原助理安装需要重启电脑")),
        wxYES_NO | wxNO_DEFAULT | wxICON_INFORMATION);
    dialog.SetYesNoLabels(wxS("立即重启"), wxS("稍后重启"));
    if (dialog.ShowModal() != wxID_YES) { canvas_->Refresh(false); return; }
    if (!wxShutdown(wxSHUTDOWN_REBOOT))
        wxMessageBox(wxS("Windows 未接受重启请求。请保存工作并从开始菜单重启电脑。"),
            wxS("请手动重启"), wxOK | wxICON_INFORMATION, this);
#endif
}
void SetupWindow::CloseWindow(wxCloseEvent& event) {
    if(Running())snapshot_=job_.Read();
    if (Running() && event.CanVeto()) {
        if (!job_.Read().cancellable) {
            closing_=true;inlineMessage_=wxS("正在完成安装，结束后将自动关闭。");UpdateControls();event.Veto();return;
        }
        if (!cancelling_) OnSecondary();
        if (Running()) {closing_ = cancelling_;event.Veto();return;}
    }
    timer_.Stop(); animation_.Stop(); job_.Cancel(); job_.Join();
    if(snapshot_.restoreOnClose) {
        snapshot_.restoreOnClose=false;
        try { setup::LaunchExistingForUpdate(snapshot_.destination); }
        catch(const std::exception& error) {
            if(event.CanVeto()) {
                inlineMessage_=ToText(error.what());closing_=false;
                UpdateControls();event.Veto();return;
            }
        }
    }
    Destroy();
}
