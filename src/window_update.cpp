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
constexpr int CornerRadius = 18;
constexpr int LabelBaseline = 63;
constexpr int ProgressTop = 87;
constexpr int ProgressHeight = 10;
constexpr int ErrorWidth = 520;
const wxColour Panel("#191B21");
const wxColour Outline("#383B45");
const wxColour Track("#393D49");
const wxColour Fill("#95ADFF");
const wxColour UnitInk("#AFB4C2");
constexpr int ErrorHeight = 352;
constexpr int DiagnosticTop = 116;
constexpr int DiagnosticHeight = 160;
constexpr auto CompletionDisplayTime = std::chrono::milliseconds(250);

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
        const auto status = cancelling_ ? wxS("正在取消更新") : wxS("更新中");
        DrawBaseline(g, {status, {ContentInset, LabelBaseline}, 21, ui::Ink, true}, false);
        const double unitLeft = DrawBaseline(g, {"%", {Width()-ContentInset, LabelBaseline}, 16, UnitInk}, true);
        const auto number = wxString::Format("%d", static_cast<int>(std::floor(value * 100)));
        DrawBaseline(g, {number, {unitLeft - 2, LabelBaseline}, 36, ui::Ink}, true);
        DrawUpdateTrack(g, Width() - 2 * ContentInset, value);
        return;
    }
    const auto title = snapshot_.phase == setup::Phase::Complete ? wxS("更新已完成，启动应用失败") :
        snapshot_.phase == setup::Phase::Cancelled ? wxS("更新已取消") :
        snapshot_.phase == setup::Phase::RestartRequired ? wxS("需要重启电脑") : wxS("更新未完成");
    ui::Text(g,{title,{Padding,91},18,ui::Ink,true});
    if (diagnosticText_->IsShown()) return;
    auto reason = inlineMessage_.empty() ? wxString::FromUTF8(setup::diagnostics::Reason(snapshot_)) : inlineMessage_;
    reason.Replace("\r"," "); reason.Replace("\n"," ");
    constexpr std::size_t LineLength = 34;
    constexpr std::size_t MaxLines = 4;
    if (reason.size()>LineLength*MaxLines) reason=reason.Left(LineLength*MaxLines-1)+wxS("…");
    for (std::size_t line=0;line<MaxLines&&line*LineLength<reason.size();++line)
        ui::Text(g,{reason.Mid(line*LineLength,LineLength),{Padding,126+line*22.0},12,ui::Muted});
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
    path_->Hide(); browse_->Hide(); copy_->Hide();
    primary_->Show(terminal); secondary_->Show(terminal);
    details_->Show(failed); logs_->Show(failed);
    if (!failed) diagnosticText_->Hide();
    primary_->Enable(terminal); secondary_->Enable(terminal);
    primary_->SetLabel(launchFailed?wxS("启动应用"):
        snapshot_.phase==setup::Phase::RestartRequired?wxS("重启选项"):wxS("重试"));
    secondary_->SetLabel(wxS("关闭"));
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
