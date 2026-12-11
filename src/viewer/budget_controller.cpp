#include "budget_controller.h"

#include <algorithm>

namespace viewer {

void BudgetController::configure(const FeatureConfig& features)
{
    _targetFpsScaling = features.is(Feature::TargetFpsBudget);
    _targetFps = features.targetFps;
    _fixedBudget = features.fixedBudget;
    // Target fps cooperates with the adaptive controller: it only moves the
    // deadzone the GPU-draw AIMD reacts to. 60 fps reproduces the historic
    // fixed values exactly (0.78*16.67 = 13.0, 0.63*16.67 = 10.5).
    if (_targetFpsScaling && _targetFps > 0.0)
    {
        const double deadlineMs = 1000.0 / std::max(_targetFps, 1.0);
        // Moderate frame-target deadzone: grow below 0.78, shrink above 0.90.
        // The old 0.78/0.63 draw-only window pinned the budget at its floor
        // even with clear GPU headroom; the maximally relaxed 0.90/0.98 pushed
        // the draw past the 60 fps deadline (p95 > 20 ms, regressing under the
        // project's 60-fps-stability prerequisite).
        _shrinkAboveMs = deadlineMs * 0.90;
        _growBelowMs = deadlineMs * 0.78;
        // The interaction clamp follows the same frame deadline when enabled;
        // --no-interactive-budget restores the historical fixed 7/12 ms window
        // and 1024..4096 budget for A/B.
        _interactiveMin = _interactiveBudgetEnabled ? 1024 : _cfg.interactiveMin;
        _interactiveMax = _interactiveBudgetEnabled ? 6144 : _cfg.interactiveMax;
        if (_interactiveBudgetEnabled)
        {
            _interactiveFastMs = deadlineMs * 0.50;   // 8.3 ms at 60 fps
            _interactiveSlowMs = deadlineMs * 0.85;   // 14.2 ms at 60 fps
        }
        else
        {
            _interactiveFastMs = _cfg.interactiveFastMs;
            _interactiveSlowMs = _cfg.interactiveSlowMs;
        }
    }
    else
    {
        _shrinkAboveMs = _cfg.shrinkAboveMs;
        _growBelowMs = _cfg.growBelowMs;
        _interactiveMin = _cfg.interactiveMin;
        _interactiveMax = _cfg.interactiveMax;
        _interactiveFastMs = _cfg.interactiveFastMs;
        _interactiveSlowMs = _cfg.interactiveSlowMs;
    }
    _adaptive = features.is(Feature::AdaptiveBudget) && _fixedBudget == 0;
    _jumpBurst = features.is(Feature::JumpBurst);
    if (_fixedBudget != 0)
        _schedBudget = _fixedBudget;
}

void BudgetController::reset()
{
    _schedBudget = _fixedBudget ? _fixedBudget : _cfg.startBudget;
    _interactiveBudget = _cfg.interactiveMin;
    _cooldown = 0;
    _burstFrames = 0;
    _history.fill(0.0);
    _historyCount = 0;
    _historyPos = 0;
    _lastSampleCount = 0;
    _totalSamples = 0;
    _lastSampleMs = 0.0;
    _controllerMs = 0.0;
    _shrinkMs = 0.0;
}

void BudgetController::onGpuSample(const GpuSampleEvent& sample)
{
    _lastSampleMs = sample.gpuMs;
    if (sample.sampleCount == _lastSampleCount)
        return; // the GL query ring keeps old results readable until reused

    _lastSampleCount = sample.sampleCount;
    ++_totalSamples;
    _history[_historyPos] = sample.gpuMs;
    _historyPos = (_historyPos + 1) % _history.size();
    _historyCount = std::min(_historyCount + 1, _history.size());
    refreshMedian();
}

void BudgetController::onCameraJump()
{
    if (_jumpBurst)
        _burstFrames = _cfg.burstFrames;
}

void BudgetController::update(bool interacting, bool complete)
{
    (void)interacting; // the clamp is applied in budgetFor(), not here

    // Single AIMD path: median of the last 8 GPU draw+cull samples, deadzone
    // scaled from the target fps when set. The retired frame-time branch
    // reacted to present/capture jitter instead (BENCHMARK §24/§29).
    if (_adaptive && !complete &&
        _totalSamples > 8 && _historyCount >= 4)
    {
        // Median of the last 8 draw+cull samples for growth/telemetry; the
        // shrink decision uses the p90 of the newest 4 so a spike sheds
        // budget within a few samples. The cooldown stops 8192 -> 1024 ->
        // 8192 ping-pong.
        if (_shrinkMs > _shrinkAboveMs)
        {
            _schedBudget = std::max<size_t>(_cfg.budgetFloor,
                static_cast<size_t>(static_cast<double>(_schedBudget) * 0.85));
            _cooldown = _cfg.cooldownFrames;
        }
        else if (_controllerMs > 0.0 && _controllerMs < _growBelowMs &&
                 _cooldown == 0)
        {
            _schedBudget = std::min<size_t>(_cfg.streamingCap,
                static_cast<size_t>(static_cast<double>(_schedBudget) * 1.10) + 1);
        }
        if (_cooldown > 0) --_cooldown;
    }

    refreshInteractiveBudget();
    if (_burstFrames > 0)
        --_burstFrames;
}

std::size_t BudgetController::budgetFor(bool interacting) const
{
    const std::size_t clamped = interacting
        ? std::min<size_t>(_schedBudget, _interactiveBudget)
        : _schedBudget;
    if (_burstFrames <= 0)
        return clamped;
    if (_burstFrames >= _cfg.burstTailFrames)
        return std::max<size_t>(clamped, _cfg.burstBudget);
    return std::max<size_t>(
        clamped,
        _cfg.burstBudget * static_cast<size_t>(_burstFrames) /
            static_cast<size_t>(_cfg.burstTailFrames));
}

std::uint32_t BudgetController::ioLoadBudgetFor(bool interacting) const
{
    // Under the deadzone there is headroom: keep the historical unlimited
    // behaviour (0). Once the measured GPU cost exceeds the shrink threshold,
    // slice uploads to one chunk while interacting and two when idle.
    if (_controllerMs <= 0.0 || _controllerMs < _shrinkAboveMs)
        return 0;
    return interacting ? 1u : 2u;
}

void BudgetController::refreshMedian()
{
    std::array<double, 8> sorted{};
    std::copy_n(_history.begin(), _historyCount, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + _historyCount);
    _controllerMs = (_historyCount % 2)
        ? sorted[_historyCount / 2]
        : 0.5 * (sorted[_historyCount / 2 - 1] + sorted[_historyCount / 2]);

    // Shrink statistic: p90 (nearest rank) of the newest four samples. With
    // four samples that is the maximum, i.e. "any recent spike counts" -
    // deliberately jumpier than the median, which still gates growth.
    std::array<double, 4> recent{};
    const std::size_t recentCount = std::min<size_t>(_historyCount, recent.size());
    for (std::size_t i = 0; i < recentCount; ++i)
        recent[i] = _history[(_historyPos + _history.size() - 1 - i) % _history.size()];
    std::sort(recent.begin(), recent.begin() + recentCount);
    const std::size_t rank = (recentCount * 9 + 9) / 10; // ceil(0.9 * count)
    _shrinkMs = recentCount ? recent[std::min(rank, recentCount) - 1] : 0.0;
}

void BudgetController::refreshInteractiveBudget()
{
    const double headroom = std::clamp(
        (_interactiveSlowMs - _controllerMs) /
            (_interactiveSlowMs - _interactiveFastMs),
        0.0, 1.0);
    _interactiveBudget = static_cast<size_t>(
        _interactiveMin +
        headroom * (_interactiveMax - _interactiveMin));
}

} // namespace viewer
