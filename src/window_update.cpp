#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif
#include "window.h"
#include "diagnostics.h"
#include <wx/brush.h>
#include <wx/pen.h>
#include <cmath>
#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#endif

namespace {
constexpr int Padding = 28;
constexpr int ContentInset = 32;
constexpr int CornerRadius = 14;
constexpr int LabelBaseline = 81;
constexpr int ProgressTop = 104;
constexpr int ProgressHeight = 7;
constexpr int ErrorWidth = 520;
const wxColour Panel("#191B21");
const wxColour Outline("#383B45");
const wxColour Track("#393D49");
const wxColour Fill("#95ADFF");
const wxColour UnitInk("#AFB4C2");
constexpr int ErrorHeight = 352;
constexpr int DiagnosticTop = 76;
constexpr int DiagnosticHeight = 146;
constexpr auto CompletionDisplayTime = std::chrono::milliseconds(250);

wxString UpdateStage(const setup::Snapshot& state) {
    if(state.detail=="请从系统托盘退出应用"||state.detail=="正在退出旧版后台"||state.detail=="正在等待相关进程退出")
        return wxString::FromUTF8(state.detail);
    if(state.detail=="等待 Windows 释放应用目录")return wxS("等待 Windows 释放应用目录");
    if(state.detail=="正在读取已下载的安装包")
        return wxS("正在读取已下载的更新包");
    if(state.detail=="正在核对已安装的运行环境和本地缓存")return wxS("正在检查运行环境");
    if(state.detail=="正在解包并检查应用与 WebView2")return wxS("正在解包并检查应用");
    switch(state.phase) {
    case setup::Phase::Checking: return wxS("正在检查安装位置");
    case setup::Phase::Resolving: return wxS("正在确认更新版本");
    case setup::Phase::Downloading: return wxS("正在下载更新包");
    case setup::Phase::Verifying: return wxS("正在校验更新包");
    case setup::Phase::PresetDownload: return state.transferring?wxS("正在下载运行环境"):wxS("正在准备运行环境");
    case setup::Phase::Environment: return wxS("正在准备运行环境");
    case setup::Phase::Installing: return wxS("正在安装更新");
    case setup::Phase::Finalizing: return wxS("正在确认安装结果");
    case setup::Phase::Complete: return wxS("正在启动应用");
    default: return wxS("正在准备更新");
    }
}

void DrawMessage(wxGraphicsContext& g,wxString text,double top,const wxColour& colour) {
    constexpr std::size_t LineLength=34;
    constexpr std::size_t MaxLines=3;
    text.Replace("\r"," ");text.Replace("\n"," ");
    if(text.size()>LineLength*MaxLines)text=text.Left(LineLength*MaxLines-1)+wxS("…");
    for(std::size_t line=0;line<MaxLines&&line*LineLength<text.size();++line)
        ui::Text(g,{text.Mid(line*LineLength,LineLength),{Padding,top+line*21.0},13,colour});
}

double DrawBaseline(wxGraphicsContext& g, const ui::Label& label, bool alignRight) {
    g.SetFont(ui::Font(label.size, label.bold), label.colour);
    wxDouble width, height, descent;
    g.GetTextExtent(label.text, &width, &height, &descent);
    const double x = alignRight ? label.position.m_x - width : label.position.m_x;
    g.DrawText(label.text, x, label.position.m_y - height + descent);
    return x;
}

void DrawUpdateTrack(wxGraphicsContext& g, double width, double value) {
    const double filled = width * value;
    ui::Rounded(g, {ContentInset, ProgressTop, width, ProgressHeight}, Track);
    if (filled > 0)
        ui::Rounded(g, {ContentInset, ProgressTop, filled, ProgressHeight}, Fill);
}
}

void SetupWindow::ShapeUpdateWindow() {
#ifdef _WIN32
    const auto size = GetSize();
    if (size.x <= 0 || size.y <= 0 || IsIconized()) return;
    const int diameter = FromDIP(2 * CornerRadius);
    if (size == updateShapeSize_ && diameter == updateShapeDiameter_) return;
    updateShapeSize_ = size;
    updateShapeDiameter_ = diameter;
    auto region = CreateRoundRectRgn(0, 0, size.x + 1, size.y + 1, diameter, diameter);
    // 设置成功后 Windows 接管区域对象。
    if (region && !SetWindowRgn(reinterpret_cast<HWND>(GetHandle()), region, TRUE))
        DeleteObject(region);
#endif
}

void SetupWindow::PaintCompactUpdate(wxGraphicsContext& g) {
    g.SetPen(wxPen(Outline, 1));
    g.SetBrush(wxBrush(Panel));
    g.DrawRoundedRectangle(0.5, 0.5, Width()-1, Height()-1, CornerRadius);
    const bool progress = Running() || snapshot_.phase == setup::Phase::Ready ||
        (snapshot_.phase == setup::Phase::Complete && inlineMessage_.empty());
    if (progress) {
        const double value = updateProgress_.Value();
        const auto status = cancelling_ ? wxString(wxS("正在取消更新")) : UpdateStage(snapshot_);
        auto version=wxString::FromUTF8(setup::Brand().name);
        if(!snapshot_.version.empty())version+=wxS("  v")+wxString::FromUTF8(snapshot_.version);
        ui::Text(g,{version,{ContentInset,24},13,UnitInk});
        DrawBaseline(g, {status, {ContentInset, LabelBaseline}, 18, ui::Ink, true}, false);
        const double unitLeft = DrawBaseline(g, {"%", {Width()-ContentInset, LabelBaseline}, 16, UnitInk}, true);
        const auto number = wxString::Format("%d", static_cast<int>(std::floor(value * 100)));
        DrawBaseline(g, {number, {unitLeft - 2, LabelBaseline}, 28, ui::Ink}, true);
        DrawUpdateTrack(g, Width() - 2 * ContentInset, value);
        return;
    }
    const auto title = snapshot_.phase == setup::Phase::Complete ? wxS("更新已完成，启动应用失败") :
        snapshot_.phase == setup::Phase::Cancelled ? wxS("更新已取消") :
        snapshot_.phase == setup::Phase::RestartRequired ? wxS("需要重启电脑") : wxS("更新未完成");
    ui::Text(g,{title,{Padding,31},18,ui::Ink,true});
    if (diagnosticText_->IsShown()) return;
    const auto reason = inlineMessage_.empty() ? wxString::FromUTF8(setup::diagnostics::Reason(snapshot_)) : inlineMessage_;
    DrawMessage(g,reason,80,ui::Ink);
    if(snapshot_.phase==setup::Phase::Failed)
        DrawMessage(g,wxString::FromUTF8(setup::diagnostics::Advice(snapshot_)),150,ui::Muted);
}

void SetupWindow::LayoutUpdateControls() {
    const auto place=[this](wxWindow* control,const wxRect& rect) {
        control->SetSize(wxRect(FromDIP(rect.GetPosition()),FromDIP(rect.GetSize())));
    };
    const int width=static_cast<int>(Width());
    const int bottom=static_cast<int>(Height())-Padding-36;
    place(primary_,{width-Padding-104,bottom,104,36});
    place(secondary_,{width-Padding-216,bottom,104,36});
    place(details_,{Padding,bottom,94,36});
    place(logs_,{Padding+98,bottom,80,36});
    place(copy_,{Padding,232,width-Padding*2,30});
    place(diagnosticText_,{Padding,DiagnosticTop,width-Padding*2,DiagnosticHeight});
}

void SetupWindow::UpdateCompactControls() {
    const bool launchFailed = snapshot_.phase == setup::Phase::Complete && !inlineMessage_.empty();
    const bool terminal = !Running() && snapshot_.phase != setup::Phase::Ready &&
        (snapshot_.phase != setup::Phase::Complete || launchFailed);
    const bool failed = snapshot_.phase == setup::Phase::Failed;
    const auto size = FromDIP(terminal ? wxSize(ErrorWidth, ErrorHeight) : wxSize(UpdateWidth, UpdateHeight));
    if (GetClientSize() != size) SetClientSize(size);
    close_->Hide();
    minimize_->Hide();
    path_->Hide(); browse_->Hide(); copy_->Show(failed);
    canvas_->SetName(failed?wxString::FromUTF8(setup::diagnostics::Reason(snapshot_)):UpdateStage(snapshot_));
    primary_->Show(terminal); secondary_->Show(terminal);
    details_->Show(failed); logs_->Show(failed);
    if (!failed) diagnosticText_->Hide();
    primary_->Enable(terminal); secondary_->Enable(terminal);
    primary_->SetLabel(launchFailed?wxS("启动应用"):
        snapshot_.phase==setup::Phase::RestartRequired?wxS("重启选项"):wxS("重试"));
    secondary_->SetLabel(snapshot_.restoreOnClose?wxS("返回原版本"):wxS("关闭"));
    logs_->Enable(!snapshot_.logPath.empty());
    LayoutUpdateControls(); canvas_->Refresh(false);
}

bool SetupWindow::AwaitUpdateCompletion() {
    if (!updateMode_ || silentUpdate_ || closing_ || IsIconized() || !IsShownOnScreen() ||
        snapshot_.phase != setup::Phase::Complete) return false;
    // 文件和环境确认完成后，先平滑走满，再让原有启动流程接管。
    if (updateProgress_.Value()<1) { WakeMotion(); return true; }
    const auto now=std::chrono::steady_clock::now();
    if (!updateCompletedAt_) updateCompletedAt_=now;
    return now-*updateCompletedAt_ < CompletionDisplayTime;
}
