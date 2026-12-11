#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <utility>

// The v6 report counts output presents and real frames over the same sample.
struct ExternalFrameGenerationActivity
{
    bool generating = false;
    double outputPerBase = 1.0;
    bool stale = false;

    static ExternalFrameGenerationActivity FromReport(bool generating, float outputFps, float baseFps)
    {
        if (!generating)
            return {};

        if (outputFps <= 0.0f || baseFps <= 0.0f || !std::isfinite(outputFps) || !std::isfinite(baseFps))
            return { true, 2.0 };

        const auto ratio = static_cast<double>(outputFps) / baseFps;
        return { true, std::clamp(ratio, 1.0, 16.0) };
    }

    uint32_t PresentsPerBase() const { return static_cast<uint32_t>(std::ceil(outputPerBase)); }

    uint32_t BaseIntervalUs(float outputFps) const
    {
        if (outputFps <= 0.0f || !std::isfinite(outputFps))
            return 0;
        const auto interval = std::round(1'000'000.0 * outputPerBase / outputFps);
        return static_cast<uint32_t>(std::min(interval, static_cast<double>((std::numeric_limits<uint32_t>::max)())));
    }
};

struct ExternalFrameGenerationReport
{
    std::string name, state, text, input;
    float displayedFps = 0.0f;
    float baseFps = 0.0f;
    bool generating = false;
};

// Quantizes the measured output/base ratio to 0.05 steps with hysteresis so finite-window FPS jitter
// does not repeatedly re-apply Reflex/InputCommon sleep modes.
class ExternalFrameGenerationRatioFilter
{
  public:
    static double Quantize(double ratio)
    {
        const double clamped = std::clamp(ratio, 1.0, 16.0);
        return std::round(clamped * 20.0) / 20.0;
    }

    double Update(bool generating, float outputFps, float baseFps)
    {
        if (!generating)
        {
            Reset();
            return 1.0;
        }

        if (outputFps <= 0.0f || baseFps <= 0.0f || !std::isfinite(outputFps) || !std::isfinite(baseFps))
        {
            if (!_active)
            {
                _active = true;
                _ratio = 2.0;
            }
            return _ratio;
        }

        const double raw = std::clamp(static_cast<double>(outputFps) / baseFps, 1.0, 16.0);
        const double quantized = Quantize(raw);
        if (!_active)
        {
            _active = true;
            _ratio = quantized;
            return _ratio;
        }

        const double deadband = (std::max)(0.10, _ratio * 0.08);
        if (std::abs(raw - _ratio) >= deadband)
            _ratio = quantized;
        return _ratio;
    }

    void Reset()
    {
        _active = false;
        _ratio = 1.0;
    }

    double Current() const { return _active ? _ratio : 1.0; }

  private:
    bool _active = false;
    double _ratio = 1.0;
};

inline bool IsExternalFrameGenerationFresh(uint64_t reportedAt, uint64_t now)
{
    return reportedAt != 0 && now >= reportedAt && now - reportedAt <= 500;
}

// Access is serialized with the plugin report. Once creation starts, a new owner cannot intercept that swap chain.
class ExternalFrameGenerationOwner
{
  public:
    enum class ClaimResult
    {
        Accepted,
        Busy,
        SwapChainStarted,
    };

    ClaimResult Claim(const void* plugin)
    {
        if (plugin == nullptr || _native || (_plugin != nullptr && _plugin != plugin))
            return ClaimResult::Busy;
        if (_plugin == nullptr && _swapChainStarted)
            return ClaimResult::SwapChainStarted;
        if (_plugin == plugin && _claimPending)
        {
            if (_swapChainStarted)
            {
                _plugin = nullptr;
                _claimPending = false;
                return ClaimResult::SwapChainStarted;
            }
            _claimPending = false;
            return ClaimResult::Accepted;
        }
        if (_plugin == nullptr)
        {
            _plugin = plugin;
            _claimPending = _installDepth > 0;
        }
        return ClaimResult::Accepted;
    }

    bool Release(const void* plugin)
    {
        if (plugin == nullptr || _plugin != plugin)
            return false;
        _plugin = nullptr;
        _claimPending = false;
        return true;
    }

    bool ReserveNative()
    {
        if (HasPlugin())
            return false;
        _native = true;
        return true;
    }

    void BeginInstall() { ++_installDepth; }

    void EndInstall()
    {
        if (_installDepth > 0 && --_installDepth == 0)
            _claimPending = false;
    }

    bool HasPlugin() const { return _plugin != nullptr; }
    void NoteSwapChainCreation() { _swapChainStarted = true; }

  private:
    const void* _plugin = nullptr;
    bool _native = false;
    bool _swapChainStarted = false;
    bool _claimPending = false;
    uint32_t _installDepth = 0;
};

// Coordinates plugin claim+transport installation against swap-chain creation, stabilizes reported ratios,
// and keeps ownership-scoped host gates (native FG enablement and native GPU timer reads) independent of
// transient generating-flag transitions.
class ExternalFrameGenerationState
{
  public:
    using ClaimResult = ExternalFrameGenerationOwner::ClaimResult;

    class ScopedInstallGate
    {
      public:
        explicit ScopedInstallGate(ExternalFrameGenerationState& state) : _state(&state)
        {
            _state->_gateMutex.lock();
            std::lock_guard<std::mutex> lock(_state->_mutex);
            _state->_owner.BeginInstall();
        }
        ~ScopedInstallGate()
        {
            if (_state != nullptr)
            {
                {
                    std::lock_guard<std::mutex> lock(_state->_mutex);
                    _state->_owner.EndInstall();
                }
                _state->_gateMutex.unlock();
            }
        }
        ScopedInstallGate(const ScopedInstallGate&) = delete;
        ScopedInstallGate& operator=(const ScopedInstallGate&) = delete;
        ScopedInstallGate(ScopedInstallGate&& other) noexcept : _state(std::exchange(other._state, nullptr)) {}
        ScopedInstallGate& operator=(ScopedInstallGate&&) = delete;

      private:
        ExternalFrameGenerationState* _state;
    };

    ScopedInstallGate AcquireInstallGate() { return ScopedInstallGate(*this); }

    void NoteSwapChainCreation()
    {
        std::lock_guard<std::recursive_mutex> gate(_gateMutex);
        std::lock_guard<std::mutex> lock(_mutex);
        _owner.NoteSwapChainCreation();
    }

    ClaimResult Report(const void* plugin, const char* name, const char* state, const char* text, const char* input,
                       float displayedFps, float baseFps, bool generating, uint64_t now)
    {
        if (plugin == nullptr)
            return ClaimResult::Busy;

        std::lock_guard<std::mutex> lock(_mutex);
        if (name == nullptr || *name == '\0')
        {
            if (!_owner.Release(plugin))
                return ClaimResult::Busy;
            _report = {};
            _reportedAt = 0;
            _ratioFilter.Reset();
            return ClaimResult::Accepted;
        }

        // Construct the report before acquiring ownership so allocation failure leaves ownership unchanged.
        const auto validRate = [](float rate) {
            return rate > 0.0f && rate <= (std::numeric_limits<float>::max)() && std::isfinite(rate) ? rate : 0.0f;
        };
        ExternalFrameGenerationReport report = { name,
                                                 state != nullptr ? state : "",
                                                 text != nullptr ? text : "",
                                                 input != nullptr ? input : "",
                                                 validRate(displayedFps),
                                                 validRate(baseFps),
                                                 generating };
        const auto claim = _owner.Claim(plugin);
        if (claim != ClaimResult::Accepted)
        {
            if (claim == ClaimResult::SwapChainStarted && !_owner.HasPlugin())
            {
                _report = {};
                _reportedAt = 0;
                _ratioFilter.Reset();
            }
            return claim;
        }

        if (!IsExternalFrameGenerationFresh(_reportedAt, now))
            _ratioFilter.Reset();
        _ratioFilter.Update(report.generating, report.displayedFps, report.baseFps);
        _report = std::move(report);
        _reportedAt = now;
        return ClaimResult::Accepted;
    }

    ExternalFrameGenerationActivity Activity(uint64_t now) const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (!_report.generating)
            return {};
        if (!IsExternalFrameGenerationFresh(_reportedAt, now))
            return { false, 1.0, true };
        return { true, _ratioFilter.Current(), false };
    }

    ExternalFrameGenerationReport Snapshot(uint64_t now) const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto report = _report;
        if (!IsExternalFrameGenerationFresh(_reportedAt, now))
        {
            report.displayedFps = 0.0f;
            report.baseFps = 0.0f;
            if (report.generating)
            {
                report.generating = false;
                report.state = "Waiting";
                report.text.clear();
            }
        }
        return report;
    }

    bool HasOwner() const
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _owner.HasPlugin();
    }

    bool AllowsNativeFg() const { return !HasOwner(); }
    bool AllowsNativeGpuTimers() const { return !HasOwner(); }

    bool ReserveNative()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _owner.ReserveNative();
    }

  private:
    std::recursive_mutex _gateMutex;
    mutable std::mutex _mutex;
    ExternalFrameGenerationOwner _owner;
    ExternalFrameGenerationReport _report;
    uint64_t _reportedAt = 0;
    ExternalFrameGenerationRatioFilter _ratioFilter;
};

enum class AntiLag2TransitionReason : uint8_t
{
    None = 0,
    Generating = 1,
    Stopped = 2,
    StaleReport = 3,
};

inline const char* AntiLag2TransitionReasonName(AntiLag2TransitionReason reason)
{
    switch (reason)
    {
    case AntiLag2TransitionReason::Generating:
        return "generating";
    case AntiLag2TransitionReason::Stopped:
        return "stopped";
    case AntiLag2TransitionReason::StaleReport:
        return "stale report";
    default:
        return "none";
    }
}

struct AntiLag2PacingCounters
{
    uint64_t suspensions = 0;
    uint64_t resumes = 0;
    uint64_t driverFailures = 0;
};

enum class AntiLag2PacingState : uint8_t
{
    Active = 0,
    PausedForExternalFg = 1,
    PausedRetryingRestore = 2,
};

inline std::string FormatAntiLag2PausedNotice(AntiLag2PacingState state, bool externalFgGenerating,
                                              const char* pluginName, const AntiLag2PacingCounters& counters)
{
    if (state == AntiLag2PacingState::Active)
        return {};

    const std::string suffix = " (suspensions: " + std::to_string(counters.suspensions) +
                               ", resumes: " + std::to_string(counters.resumes) +
                               ", failures: " + std::to_string(counters.driverFailures) + ").";

    if (state == AntiLag2PacingState::PausedRetryingRestore)
        return "FSR Anti-Lag 2.0 pacing is still paused while driver restore retries" + suffix;

    if (!externalFgGenerating)
        return "FSR Anti-Lag 2.0 pacing is still paused pending driver restore" + suffix;

    const char* fgName = (pluginName != nullptr && *pluginName != '\0') ? pluginName : "external frame generation";
    return std::string("FSR Anti-Lag 2.0 pacing is paused while ") + fgName + " is generating" + suffix;
}

// Coordinates Anti-Lag 2 call-spot tracking and sleep-pacing suspension while an external frame-generation
// plugin is actively generating. Under Plugin API v6 the host does not receive per-present real/interpolated
// tags from the external presenter worker, so untyped generated presents corrupt amdxc64's Anti-Lag 2 pacing
// model. While a fresh external report says generating:
//   - On the game thread, plans a single transition to disabled (eMode = Off, maxFPS = 0) if the driver was
//     enabled, and commits tracked state + counters only after the driver confirms success.
//   - On driver update failure, keeps tracked state truthful, increments driverFailures, emits a warning, and
//     retries on a bounded exponential schedule (250 ms..5000 ms) with no per-frame spam.
//   - Skips MarkEndOfFrameRendering and async frame-type updates while generating.
//   - Keeps CallSpot frame counters synchronized across suspend/resume so resuming never flips call spots
//     or double-sleeps.
//   - Logs the first 8 confirmed suspend/resume transitions at INFO with reason (generating, stopped, stale
//     report), then at most one INFO summary line per 10 s with cumulative counts.
//   - Never invokes Anti-Lag 2 driver updates from the presenter worker thread.
class AntiLag2ExternalFgPacingController
{
  public:
    enum class CallSpot : uint8_t
    {
        SleepCall = 0,
        SimulationStart = 1,
    };

    enum class UpdateAction : uint8_t
    {
        Skip = 0,          // Do not invoke AntiLag2::Update
        DisableDriver = 1, // Invoke AntiLag2::Update(ctx, false, 0) on the game thread to clear eMode=On
        Pace = 2,          // Invoke AntiLag2::Update(ctx, updateEnabled, updateMaxFps) on the game thread
    };

    enum class TransitionLogKind : uint8_t
    {
        None = 0,
        InfoSuspended = 1,
        InfoResumed = 2,
        InfoSummary = 3,
        WarnDriverFailure = 4,
    };

    struct SleepPlan
    {
        UpdateAction action = UpdateAction::Skip;
        bool desiredEnabled = false;
        bool updateEnabled = false;
        unsigned int updateMaxFps = 0;
        AntiLag2TransitionReason reason = AntiLag2TransitionReason::None;
        bool activeCallSpot = false;
        bool markSuspendedNoDriverCall = false;
    };

    struct TransitionLog
    {
        TransitionLogKind kind = TransitionLogKind::None;
        AntiLag2TransitionReason reason = AntiLag2TransitionReason::None;
        UpdateAction failedAction = UpdateAction::Skip;
        bool currentlySuspended = false;
        uint64_t suppressedTransitions = 0;
        uint64_t nextRetryDelayMs = 0;
        AntiLag2PacingCounters counters {};
    };

    static constexpr uint64_t kCallSpotSwitchThreshold = 20;
    static constexpr uint64_t kInitialInfoTransitionBudget = 8;
    static constexpr uint64_t kSummaryIntervalMs = 10'000;
    static constexpr uint64_t kInitialRetryBackoffMs = 250;
    static constexpr uint64_t kMaxRetryBackoffMs = 5'000;

    static bool CanLimitFps(bool desiredEnabled, bool externalFgGenerating)
    {
        return desiredEnabled && !externalFgGenerating;
    }

    static bool ShouldSuspendPacing(bool desiredEnabled, bool externalFgGenerating)
    {
        return desiredEnabled && externalFgGenerating;
    }

    static bool ShouldMarkEndOfFrame(bool externalFgGenerating) { return !externalFgGenerating; }

    static bool ShouldForwardAsyncFrameType(bool externalFgGenerating) { return !externalFgGenerating; }

    SleepPlan OnSleep(bool desiredEnabled, unsigned int desiredMaxFps,
                      const ExternalFrameGenerationActivity& externalFg, uint64_t nowMs)
    {
        _lastSleepFramecount = _simulationFramecount;

        // Inputs that only sleep (OptiScaler's present markers) never send a simulation start to switch with.
        if (_simulationFramecount == 0)
            _currentCallSpot = CallSpot::SleepCall;

        if (_currentCallSpot == CallSpot::SleepCall)
            return PlanPacing(desiredEnabled, desiredMaxFps, externalFg, nowMs);

        return {};
    }

    SleepPlan OnSimulationStart(bool desiredEnabled, unsigned int desiredMaxFps,
                                const ExternalFrameGenerationActivity& externalFg, uint64_t nowMs)
    {
        ++_simulationFramecount;

        if (_lastSleepFramecount + kCallSpotSwitchThreshold < _simulationFramecount)
            _currentCallSpot = CallSpot::SimulationStart;
        else
            _currentCallSpot = CallSpot::SleepCall;

        if (_currentCallSpot == CallSpot::SimulationStart)
            return PlanPacing(desiredEnabled, desiredMaxFps, externalFg, nowMs);

        return {};
    }

    TransitionLog CompleteUpdate(const SleepPlan& plan, bool driverSucceeded, uint64_t nowMs)
    {
        TransitionLog log {};
        if (!plan.activeCallSpot)
            return log;

        if (plan.action != UpdateAction::Skip)
        {
            if (!driverSucceeded)
            {
                const uint32_t shift = (std::min)(_consecutiveFailures, 5u);
                const uint64_t delay = (std::min)(kInitialRetryBackoffMs << shift, kMaxRetryBackoffMs);
                if (_consecutiveFailures < 32u)
                    ++_consecutiveFailures;
                _retryAction = plan.action;
                _nextRetryAtMs = nowMs + delay;
                ++_driverFailures;
                _driverFailuresAtomic.store(_driverFailures, std::memory_order_release);
                PublishState();

                log.kind = TransitionLogKind::WarnDriverFailure;
                log.reason = plan.reason;
                log.failedAction = plan.action;
                log.currentlySuspended = _pacingSuspended;
                log.nextRetryDelayMs = delay;
                log.counters = CountersSnapshot();
                return log;
            }

            ClearRetryBackoff();

            if (plan.action == UpdateAction::DisableDriver)
            {
                _driverEnabled = false;
                _driverMaxFps = 0;

                if (plan.desiredEnabled && !_pacingSuspended)
                {
                    _pacingSuspended = true;
                    PublishState();
                    ++_suspensions;
                    _suspensionsAtomic.store(_suspensions, std::memory_order_release);
                    return RecordTransition(TransitionLogKind::InfoSuspended, AntiLag2TransitionReason::Generating,
                                            nowMs);
                }

                if (!plan.desiredEnabled && _pacingSuspended)
                {
                    _pacingSuspended = false;
                    PublishState();
                }
            }
            else if (plan.action == UpdateAction::Pace)
            {
                _driverEnabled = plan.updateEnabled;
                _driverMaxFps = plan.updateMaxFps;

                if (_pacingSuspended)
                {
                    _pacingSuspended = false;
                    PublishState();
                    if (plan.updateEnabled)
                    {
                        ++_resumes;
                        _resumesAtomic.store(_resumes, std::memory_order_release);
                        return RecordTransition(TransitionLogKind::InfoResumed, plan.reason, nowMs);
                    }
                }
            }
        }
        else
        {
            if (plan.markSuspendedNoDriverCall && !_pacingSuspended)
            {
                _pacingSuspended = true;
                PublishState();
                ++_suspensions;
                _suspensionsAtomic.store(_suspensions, std::memory_order_release);
                return RecordTransition(TransitionLogKind::InfoSuspended, AntiLag2TransitionReason::Generating, nowMs);
            }

            if (!plan.desiredEnabled && _pacingSuspended && plan.reason == AntiLag2TransitionReason::Generating)
            {
                _pacingSuspended = false;
                PublishState();
            }
        }

        return MaybeFlushSummary(nowMs);
    }

    AntiLag2PacingState PacingState() const { return _pacingStateAtomic.load(std::memory_order_acquire); }

    bool IsSuspended() const { return PacingState() != AntiLag2PacingState::Active; }

    bool IsRestoreRetryPending() const { return PacingState() == AntiLag2PacingState::PausedRetryingRestore; }

    AntiLag2PacingCounters Counters() const
    {
        return {
            _suspensionsAtomic.load(std::memory_order_acquire),
            _resumesAtomic.load(std::memory_order_acquire),
            _driverFailuresAtomic.load(std::memory_order_acquire),
        };
    }

    CallSpot CurrentCallSpot() const { return _currentCallSpot; }

    bool DriverActive() const { return _driverEnabled || _driverMaxFps != 0; }

    void Reset()
    {
        _lastSleepFramecount = 0;
        _simulationFramecount = 0;
        _currentCallSpot = CallSpot::SimulationStart;
        _driverEnabled = false;
        _driverMaxFps = 0;
        _pacingSuspended = false;
        _suspensions = 0;
        _resumes = 0;
        _driverFailures = 0;
        _totalTransitions = 0;
        _suppressedTransitions = 0;
        _lastInfoLogMs = 0;
        _lastSuppressedReason = AntiLag2TransitionReason::None;
        ClearRetryBackoff();
        PublishState();
        _suspensionsAtomic.store(0, std::memory_order_release);
        _resumesAtomic.store(0, std::memory_order_release);
        _driverFailuresAtomic.store(0, std::memory_order_release);
    }

  private:
    void PublishState()
    {
        const bool retryingRestore = _pacingSuspended && _retryAction == UpdateAction::Pace && _consecutiveFailures > 0;
        const auto state = !_pacingSuspended ? AntiLag2PacingState::Active
                           : retryingRestore ? AntiLag2PacingState::PausedRetryingRestore
                                             : AntiLag2PacingState::PausedForExternalFg;
        _pacingStateAtomic.store(state, std::memory_order_release);
    }

    void ClearRetryBackoff()
    {
        _consecutiveFailures = 0;
        _nextRetryAtMs = 0;
        _retryAction = UpdateAction::Skip;
        PublishState();
    }

    bool IsRetryBackedOff(UpdateAction action, uint64_t nowMs) const
    {
        return _retryAction == action && _consecutiveFailures > 0 && nowMs < _nextRetryAtMs;
    }

    AntiLag2PacingCounters CountersSnapshot() const { return { _suspensions, _resumes, _driverFailures }; }

    SleepPlan PlanPacing(bool desiredEnabled, unsigned int desiredMaxFps,
                         const ExternalFrameGenerationActivity& externalFg, uint64_t nowMs)
    {
        SleepPlan plan {};
        plan.activeCallSpot = true;
        plan.desiredEnabled = desiredEnabled;

        if (externalFg.generating)
        {
            plan.reason = AntiLag2TransitionReason::Generating;

            if (_driverEnabled || _driverMaxFps != 0)
            {
                if (_retryAction != UpdateAction::DisableDriver)
                    ClearRetryBackoff();

                if (IsRetryBackedOff(UpdateAction::DisableDriver, nowMs))
                {
                    plan.action = UpdateAction::Skip;
                    return plan;
                }

                plan.action = UpdateAction::DisableDriver;
                plan.updateEnabled = false;
                plan.updateMaxFps = 0;
                return plan;
            }

            ClearRetryBackoff();
            plan.action = UpdateAction::Skip;
            plan.markSuspendedNoDriverCall = desiredEnabled && !_pacingSuspended;
            return plan;
        }

        plan.reason = externalFg.stale ? AntiLag2TransitionReason::StaleReport : AntiLag2TransitionReason::Stopped;

        if (_retryAction != UpdateAction::Pace)
            ClearRetryBackoff();

        if (IsRetryBackedOff(UpdateAction::Pace, nowMs))
        {
            plan.action = UpdateAction::Skip;
            return plan;
        }

        plan.action = UpdateAction::Pace;
        plan.updateEnabled = desiredEnabled;
        plan.updateMaxFps = desiredMaxFps;
        return plan;
    }

    TransitionLog RecordTransition(TransitionLogKind kind, AntiLag2TransitionReason reason, uint64_t nowMs)
    {
        TransitionLog log {};
        log.reason = reason;
        log.currentlySuspended = _pacingSuspended;
        log.counters = CountersSnapshot();

        ++_totalTransitions;
        if (_totalTransitions <= kInitialInfoTransitionBudget)
        {
            _lastInfoLogMs = nowMs;
            log.kind = kind;
            return log;
        }

        if (nowMs >= _lastInfoLogMs && nowMs - _lastInfoLogMs >= kSummaryIntervalMs)
        {
            log.kind = TransitionLogKind::InfoSummary;
            log.suppressedTransitions = _suppressedTransitions + 1;
            _suppressedTransitions = 0;
            _lastSuppressedReason = AntiLag2TransitionReason::None;
            _lastInfoLogMs = nowMs;
            return log;
        }

        ++_suppressedTransitions;
        _lastSuppressedReason = reason;
        log.kind = TransitionLogKind::None;
        return log;
    }

    TransitionLog MaybeFlushSummary(uint64_t nowMs)
    {
        TransitionLog log {};
        if (_suppressedTransitions == 0)
            return log;
        if (nowMs < _lastInfoLogMs || nowMs - _lastInfoLogMs < kSummaryIntervalMs)
            return log;

        log.kind = TransitionLogKind::InfoSummary;
        log.reason = _lastSuppressedReason;
        log.currentlySuspended = _pacingSuspended;
        log.suppressedTransitions = _suppressedTransitions;
        log.counters = CountersSnapshot();
        _suppressedTransitions = 0;
        _lastSuppressedReason = AntiLag2TransitionReason::None;
        _lastInfoLogMs = nowMs;
        return log;
    }

    uint64_t _lastSleepFramecount = 0;
    uint64_t _simulationFramecount = 0;
    CallSpot _currentCallSpot = CallSpot::SimulationStart;
    bool _driverEnabled = false;
    unsigned int _driverMaxFps = 0;
    bool _pacingSuspended = false;
    uint64_t _suspensions = 0;
    uint64_t _resumes = 0;
    uint64_t _driverFailures = 0;
    uint64_t _totalTransitions = 0;
    uint64_t _suppressedTransitions = 0;
    uint64_t _lastInfoLogMs = 0;
    AntiLag2TransitionReason _lastSuppressedReason = AntiLag2TransitionReason::None;
    uint32_t _consecutiveFailures = 0;
    uint64_t _nextRetryAtMs = 0;
    UpdateAction _retryAction = UpdateAction::Skip;
    std::atomic<AntiLag2PacingState> _pacingStateAtomic { AntiLag2PacingState::Active };
    std::atomic<uint64_t> _suspensionsAtomic { 0 };
    std::atomic<uint64_t> _resumesAtomic { 0 };
    std::atomic<uint64_t> _driverFailuresAtomic { 0 };
};
