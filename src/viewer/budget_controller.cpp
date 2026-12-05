#include "budget_controller.h"

#include <algorithm>

namespace viewer {

void BudgetController::configure(const FeatureConfig& features)
{
    _targetFpsMode = features.is(Feature::TargetFpsBudget);
    _targetFps = features.targetFps;
    _fixedBudget = features.fixedBudget;
    _adaptive = features.is(Feature::AdaptiveBudget) && !_targetFpsMode &&
                _fixedBudget == 0;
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

void BudgetController::update(bool interacting, bool complete, double frameMs)
{
    (void)interacting; // the clamp is applied in budgetFor(), not here

    if (_targetFpsMode && !complete)
    {
        const double deadlineMs = 1000.0 / std::max(_targetFps, 1.0);
        if (frameMs > deadlineMs * 1.10)
            _schedBudget = std::max<size_t>(_cfg.minBudget,
                static_cast<size_t>(static_cast<double>(_schedBudget) * 0.8));
        else if (frameMs < deadlineMs * 0.75)
            _schedBudget = std::min<size_t>(_cfg.maxBudget,
                static_cast<size_t>(static_cast<double>(_schedBudget) * 1.25) + 1);
    }
    else if (_adaptive && !complete &&
             _totalSamples > 8 && _historyCount >= 4)
    {
        // Median of the last 8 draw+cull samples instead of one spike; the
        // cooldown stops an 8192 -> 1024 -> 8192 ping-pong.
        if (_controllerMs > _cfg.shrinkAboveMs)
        {
            _schedBudget = std::max<size_t>(_cfg.budgetFloor,
                static_cast<size_t>(static_cast<double>(_schedBudget) * 0.85));
            _cooldown = _cfg.cooldownFrames;
        }
        else if (_controllerMs > 0.0 && _controllerMs < _cfg.growBelowMs &&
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

void BudgetController::refreshMedian()
{
    std::array<double, 8> sorted{};
    std::copy_n(_history.begin(), _historyCount, sorted.begin());
    std::sort(sorted.begin(), sorted.begin() + _historyCount);
    _controllerMs = (_historyCount % 2)
        ? sorted[_historyCount / 2]
        : 0.5 * (sorted[_historyCount / 2 - 1] + sorted[_historyCount / 2]);
}

void BudgetController::refreshInteractiveBudget()
{
    const double headroom = std::clamp(
        (_cfg.interactiveSlowMs - _controllerMs) /
            (_cfg.interactiveSlowMs - _cfg.interactiveFastMs),
        0.0, 1.0);
    _interactiveBudget = static_cast<size_t>(
        _cfg.interactiveMin +
        headroom * (_cfg.interactiveMax - _cfg.interactiveMin));
}

} // namespace viewer
