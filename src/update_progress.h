#pragma once
#include "installer.h"
#include <algorithm>
#include <array>

namespace setup {
class UpdateProgress {
public:
    void Reset(double start = 0) {
        stages_.fill(0);
        start_ = std::clamp(start, 0.0, BeforeCompletion);
        target_ = visible_ = start_;
    }
    void Observe(const Snapshot& state) {
        if (state.phase == Phase::Complete) { target_ = 1; return; }
        const auto stage = StageIndex(state.phase);
        if (stage < 0) { target_ = visible_; return; }
        for (std::size_t index = 0; index < stages_.size(); ++index)
            if (index < state.completedStages || state.reused[index]) stages_[index] = 1;
        if (state.phaseTotal) stages_[stage] = std::max(stages_[stage],
            std::min(1.0, state.phaseDone / double(state.phaseTotal)));
        double completed = 0;
        for (std::size_t index = 0; index < stages_.size(); ++index)
            completed += stages_[index] * Weights[index];
        target_ = std::max(target_, std::min(start_ + (1-start_)*completed, BeforeCompletion));
    }
    void CatchUp() { visible_ = target_; }
    void Advance(double seconds) {
        const auto step = std::clamp(seconds, 0.0, MaximumFrameSeconds) * MaximumProgressPerSecond;
        visible_ = std::min(target_, visible_ + step);
    }
    double Value() const { return visible_; }
private:
    // 按工作阶段折算总进度，只跟随已完成的工作；计时仅用于平滑显示。
    inline static constexpr std::array<double, StageCount> Weights{0.03, 0.02, 0.40, 0.10, 0.10, 0.20, 0.10, 0.05};
    static constexpr double BeforeCompletion = 0.99;
    static constexpr double MaximumProgressPerSecond = 0.18;
    static constexpr double MaximumFrameSeconds = 0.1;
    std::array<double, StageCount> stages_{};
    double start_ = 0;
    double target_ = 0;
    double visible_ = 0;
};
}
