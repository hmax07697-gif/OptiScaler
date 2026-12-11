// WrongGPU edition: tests of OptiScaler/misc/WrongGpuHostEvent.h (what the version box does with WrongGPU's result, and
// the list order of WrongGPU's model entries against the copied wg_model_entries.h). Built and run by
// .github/workflows/wronggpu-edition-tests.yml:  cl /EHsc /std:c++17 /I OptiScaler/misc host_event_test.cpp

#include "WrongGpuHostEvent.h"
#include "../OptiScaler/plugins/ExternalFrameGeneration.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

static int g_checks = 0, g_failures = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++g_checks;                                                                                                    \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            ++g_failures;                                                                                              \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
        }                                                                                                              \
    } while (0)

using namespace wronggpu_edition;

static int32_t g_lastVersion = 0;
static int32_t FakeHostSelected(uint64_t versionId)
{
    g_lastVersion = static_cast<int32_t>(versionId);
    return versionId == 7 ? 1 : versionId == 9 ? -1 : 0;
}

static void TestExternalFrameGeneration()
{
    using Claim = ExternalFrameGenerationOwner::ClaimResult;
    ExternalFrameGenerationOwner owner;
    int first = 0;
    int second = 0;

    CHECK(owner.Claim(&first) == Claim::Accepted);
    CHECK(owner.Claim(&first) == Claim::Accepted);
    CHECK(owner.HasPlugin());
    CHECK(owner.Claim(&second) == Claim::Busy);
    CHECK(!owner.Release(&second) && !owner.ReserveNative());
    CHECK(owner.Release(&first) && !owner.HasPlugin());
    CHECK(owner.Claim(&second) == Claim::Accepted);
    owner.NoteSwapChainCreation();
    CHECK(owner.Claim(&second) == Claim::Accepted);
    CHECK(owner.Release(&second) && !owner.HasPlugin());
    CHECK(owner.Claim(&first) == Claim::SwapChainStarted);
    CHECK(owner.ReserveNative());
    CHECK(owner.Claim(&first) == Claim::Busy);

    CHECK(IsExternalFrameGenerationFresh(100, 600));
    CHECK(!IsExternalFrameGenerationFresh(100, 601));
    CHECK(!IsExternalFrameGenerationFresh(0, 100));
    CHECK(!IsExternalFrameGenerationFresh(600, 100));

    const auto realOnly = ExternalFrameGenerationActivity::FromReport(false, 240.0f, 40.0f);
    CHECK(!realOnly.generating && realOnly.PresentsPerBase() == 1);
    CHECK(realOnly.BaseIntervalUs(240.0f) == 4167);

    for (uint32_t multiplier : { 4u, 5u, 6u })
    {
        const auto generating = ExternalFrameGenerationActivity::FromReport(true, 40.0f * multiplier, 40.0f);
        CHECK(generating.generating && generating.PresentsPerBase() == multiplier);
        CHECK(generating.BaseIntervalUs(40.0f * multiplier) == 25000);
        CHECK(10 * generating.PresentsPerBase() >= 10 * multiplier);
        CHECK(20 * generating.PresentsPerBase() >= 20 * multiplier);
    }

    const auto fractional = ExternalFrameGenerationActivity::FromReport(true, 200.0f, 55.0f);
    CHECK(fractional.PresentsPerBase() == 4);
    CHECK(fractional.BaseIntervalUs(150.0f) == 24242);
    CHECK(fractional.BaseIntervalUs(0.0f) == 0);
    CHECK(ExternalFrameGenerationActivity::FromReport(true, 0.0f, 0.0f).PresentsPerBase() == 2);

    // R3A-6 / R3A-9: quantized ratio with hysteresis absorbs +/-5-7% window jitter without re-applying limits,
    // while real multiplier transitions and drops update cleanly.
    {
        ExternalFrameGenerationRatioFilter filter;
        CHECK(filter.Update(true, 120.0f, 40.0f) == 3.0);
        const auto baseUs = ExternalFrameGenerationActivity{ true, filter.Current() }.BaseIntervalUs(120.0f);
        const float baseReflex = 120.0f / static_cast<float>(filter.Current());
        for (float outFps : { 116.0f, 124.0f, 115.0f, 126.0f, 118.0f, 122.0f })
        {
            CHECK(filter.Update(true, outFps, 40.0f) == 3.0);
            const ExternalFrameGenerationActivity act { true, filter.Current() };
            CHECK(act.BaseIntervalUs(120.0f) == baseUs);
            CHECK(120.0f / static_cast<float>(filter.Current()) == baseReflex);
        }
        // Invalid/zero rate while already active keeps current ratio instead of snapping to 2.0.
        CHECK(filter.Update(true, 0.0f, 0.0f) == 3.0);
        // Real multiplier transition 3x -> 4x updates immediately (quantized to 0.05).
        CHECK(filter.Update(true, 160.0f, 40.0f) == 4.0);
        // Jitter at 4x (+/-7%) stays locked at 4.0.
        CHECK(filter.Update(true, 152.0f, 40.0f) == 4.0);
        CHECK(filter.Update(true, 168.0f, 40.0f) == 4.0);
        // Real sustained drop 4.0 -> 3.2 updates immediately.
        CHECK(filter.Update(true, 128.0f, 40.0f) == 3.2);
        // Generating -> false resets to 1.0.
        CHECK(filter.Update(false, 128.0f, 40.0f) == 1.0 && filter.Current() == 1.0);
    }

    // R3A-2 / R3A-4 / R3A-7 / R3A-11: ExternalFrameGenerationState coordinates claim+install atomicity against
    // swap-chain creation, keeps ownership gates (native FG + native GPU timers) closed across report transitions
    // until release, and stabilizes activity reports.
    {
        ExternalFrameGenerationState state;
        int pluginA = 0;
        CHECK(state.AllowsNativeFg() && state.AllowsNativeGpuTimers());

        // Atomic ordering: while pluginA holds the install gate (claim + transport install), swap-chain creation on
        // another thread blocks until install finishes, so creation never races past an incomplete transport.
        std::atomic<bool> inGate { false };
        std::atomic<bool> installFinished { false };
        std::atomic<bool> creationSawFinishedInstall { false };
        std::thread installer([&]() {
            auto gate = state.AcquireInstallGate();
            CHECK(state.Report(&pluginA, "WrongGPU", "Waiting", nullptr, "DLSS FG", 0.0f, 0.0f, false, 1000) ==
                  Claim::Accepted);
            inGate.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            installFinished.store(true, std::memory_order_release);
            CHECK(state.Report(&pluginA, "WrongGPU", "Waiting", "Waiting", "DLSS FG", 0.0f, 0.0f, false, 1040) ==
                  Claim::Accepted);
        });
        while (!inGate.load(std::memory_order_acquire))
            std::this_thread::yield();
        std::thread creator([&]() {
            state.NoteSwapChainCreation();
            creationSawFinishedInstall.store(installFinished.load(std::memory_order_acquire),
                                             std::memory_order_release);
        });
        installer.join();
        creator.join();
        CHECK(creationSawFinishedInstall.load());
        CHECK(state.HasOwner());

        // R3A-4 / R3A-7 / R3A-11: across Generating -> RealOnly -> Waiting -> Stale, ownership gates stay closed
        // (native FG off, native GPU timers off) while fallback limiter activity tracks only fresh generating reports.
        CHECK(state.Report(&pluginA, "WrongGPU", "3x", "Generating 3x", "DLSS FG", 120.0f, 40.0f, true, 2000) ==
              Claim::Accepted);
        CHECK(!state.AllowsNativeFg() && !state.AllowsNativeGpuTimers());
        CHECK(state.Activity(2100).generating && state.Activity(2100).outputPerBase == 3.0);
        // Jittered report keeps quantized ratio at 3.0.
        CHECK(state.Report(&pluginA, "WrongGPU", "3x", "Generating 3x", "DLSS FG", 124.0f, 40.0f, true, 2200) ==
              Claim::Accepted);
        CHECK(state.Activity(2250).outputPerBase == 3.0);
        // Real-only transition: fallback limiter resumes (!generating), but native FG and native timers stay blocked!
        CHECK(state.Report(&pluginA, "WrongGPU", "Real only", "Real frames only", "DLSS FG", 0.0f, 0.0f, false, 2300) ==
              Claim::Accepted);
        CHECK(!state.Activity(2350).generating);
        CHECK(!state.AllowsNativeFg() && !state.AllowsNativeGpuTimers());
        // Stale report (> 500 ms): fallback limiter resumes, native FG and native timers still stay blocked!
        CHECK(state.Report(&pluginA, "WrongGPU", "3x", "Generating 3x", "DLSS FG", 120.0f, 40.0f, true, 3000) ==
              Claim::Accepted);
        CHECK(!state.Activity(3501).generating);
        CHECK(!state.AllowsNativeFg() && !state.AllowsNativeGpuTimers());
        // Release restores native FG and native GPU timer reads, and refuses late re-claim after swap-chain creation.
        CHECK(state.Report(&pluginA, nullptr, nullptr, nullptr, nullptr, 0.0f, 0.0f, false, 3600) == Claim::Accepted);
        CHECK(!state.HasOwner() && state.AllowsNativeFg() && state.AllowsNativeGpuTimers());
        CHECK(state.Report(&pluginA, "WrongGPU", "Waiting", nullptr, "DLSS FG", 0.0f, 0.0f, false, 3700) ==
              Claim::SwapChainStarted);
    }

    // R3A-2: same-thread reentrant NoteSwapChainCreation during an unconfirmed install does not deadlock and
    // revokes the pending claim on post-install confirmation.
    {
        ExternalFrameGenerationState state;
        int pluginB = 0;
        {
            auto gate = state.AcquireInstallGate();
            CHECK(state.Report(&pluginB, "WrongGPU", "Waiting", nullptr, "DLSS FG", 0.0f, 0.0f, false, 1000) ==
                  Claim::Accepted);
            state.NoteSwapChainCreation();
            CHECK(state.Report(&pluginB, "WrongGPU", "Waiting", "Waiting", "DLSS FG", 0.0f, 0.0f, false, 1010) ==
                  Claim::SwapChainStarted);
        }
        CHECK(!state.HasOwner() && state.AllowsNativeFg() && state.AllowsNativeGpuTimers());
    }
}

static void TestAntiLag2ExternalFgPacing()
{
    using Action = AntiLag2ExternalFgPacingController::UpdateAction;
    using Spot = AntiLag2ExternalFgPacingController::CallSpot;
    using LogKind = AntiLag2ExternalFgPacingController::TransitionLogKind;
    using Reason = AntiLag2TransitionReason;
    using Claim = ExternalFrameGenerationOwner::ClaimResult;

    // Static policy predicates and reason labels.
    CHECK(AntiLag2ExternalFgPacingController::CanLimitFps(true, false));
    CHECK(!AntiLag2ExternalFgPacingController::CanLimitFps(true, true));
    CHECK(!AntiLag2ExternalFgPacingController::CanLimitFps(false, false));
    CHECK(!AntiLag2ExternalFgPacingController::CanLimitFps(false, true));
    CHECK(AntiLag2ExternalFgPacingController::ShouldSuspendPacing(true, true));
    CHECK(!AntiLag2ExternalFgPacingController::ShouldSuspendPacing(false, true));
    CHECK(!AntiLag2ExternalFgPacingController::ShouldSuspendPacing(true, false));
    CHECK(AntiLag2ExternalFgPacingController::ShouldMarkEndOfFrame(false));
    CHECK(!AntiLag2ExternalFgPacingController::ShouldMarkEndOfFrame(true));
    CHECK(AntiLag2ExternalFgPacingController::ShouldForwardAsyncFrameType(false));
    CHECK(!AntiLag2ExternalFgPacingController::ShouldForwardAsyncFrameType(true));
    CHECK(std::string(AntiLag2TransitionReasonName(Reason::Generating)) == "generating");
    CHECK(std::string(AntiLag2TransitionReasonName(Reason::Stopped)) == "stopped");
    CHECK(std::string(AntiLag2TransitionReasonName(Reason::StaleReport)) == "stale report");

    // N = 1 (x2, 2 presents/game frame) and N = 3 (x4, 4 presents/game frame):
    // verifies Anti-Lag 2 sleep count and simulated pacing time per game frame, zero sleeps/driver calls on
    // the presenter worker thread, single eMode=Off transition on suspend, INFO transition logging with reasons
    // (generating, stopped, stale report) and counters, real-only resume, and stale-report (> 500 ms) fallback.
    for (uint32_t generatedCount : { 1u, 3u })
    {
        const uint32_t presentsPerGameFrame = generatedCount + 1u;
        const std::thread::id gameThreadId = std::this_thread::get_id();

        ExternalFrameGenerationState fgState;
        int plugin = 0;
        AntiLag2ExternalFgPacingController controller;

        struct MockDriver
        {
            std::thread::id expectedGameThread {};
            bool driverEnabled = false;
            unsigned int driverMaxFps = 0;
            bool nextCallFails = false;
            uint32_t updateCalls = 0;
            uint32_t enabledSleepCalls = 0;
            uint32_t disableDriverCalls = 0;
            uint32_t markEndOfFrameCalls = 0;
            uint32_t asyncFrameTypeCalls = 0;
            uint64_t addedSleepUs = 0;
            uint32_t infoSuspendedLogs = 0;
            uint32_t infoResumedLogs = 0;
            uint32_t infoSummaryLogs = 0;
            uint32_t warnFailureLogs = 0;
            Reason lastInfoReason = Reason::None;
            std::atomic<uint32_t> wrongThreadCalls { 0 };

            AntiLag2ExternalFgPacingController::TransitionLog
            Execute(AntiLag2ExternalFgPacingController& ctrl,
                    const AntiLag2ExternalFgPacingController::SleepPlan& plan, uint64_t nowMs)
            {
                bool succeeded = true;
                if (plan.activeCallSpot && plan.action != Action::Skip)
                {
                    if (std::this_thread::get_id() != expectedGameThread)
                        wrongThreadCalls.fetch_add(1, std::memory_order_relaxed);

                    ++updateCalls;
                    if (nextCallFails)
                    {
                        succeeded = false;
                        nextCallFails = false;
                    }
                    else
                    {
                        driverEnabled = plan.updateEnabled;
                        driverMaxFps = plan.updateMaxFps;
                        if (plan.action == Action::DisableDriver)
                        {
                            ++disableDriverCalls;
                            // eMode = 2 (Off) precedes UpdateAntiLagState(nullptr) -> 0 sleep.
                        }
                        else if (plan.action == Action::Pace && plan.updateEnabled)
                        {
                            ++enabledSleepCalls;
                            addedSleepUs += 12'000;
                        }
                    }
                }

                const auto log = ctrl.CompleteUpdate(plan, succeeded, nowMs);
                switch (log.kind)
                {
                case LogKind::InfoSuspended:
                    ++infoSuspendedLogs;
                    lastInfoReason = log.reason;
                    break;
                case LogKind::InfoResumed:
                    ++infoResumedLogs;
                    lastInfoReason = log.reason;
                    break;
                case LogKind::InfoSummary:
                    ++infoSummaryLogs;
                    lastInfoReason = log.reason;
                    break;
                case LogKind::WarnDriverFailure:
                    ++warnFailureLogs;
                    break;
                case LogKind::None:
                default:
                    break;
                }
                return log;
            }
        } driver;
        driver.expectedGameThread = gameThreadId;

        auto runGameFrame = [&](bool desiredEnabled, unsigned int maxFps, uint64_t nowMs) {
            const auto act = fgState.Activity(nowMs);
            driver.Execute(controller, controller.OnSleep(desiredEnabled, maxFps, act, nowMs), nowMs);
            driver.Execute(controller, controller.OnSimulationStart(desiredEnabled, maxFps, act, nowMs), nowMs);
            if (AntiLag2ExternalFgPacingController::ShouldMarkEndOfFrame(act.generating))
                ++driver.markEndOfFrameCalls;
            if (AntiLag2ExternalFgPacingController::ShouldForwardAsyncFrameType(act.generating))
                ++driver.asyncFrameTypeCalls;
        };

        // Phase A: pre-FG (Waiting / real-only), 10 game frames -> 1 AL2 sleep per game frame.
        CHECK(fgState.Report(&plugin, "WrongGPU", "Waiting", "Waiting", "DLSS FG", 0.0f, 0.0f, false, 1000) ==
              Claim::Accepted);
        for (uint32_t f = 0; f < 10; ++f)
            runGameFrame(true, 0, 1000 + f * 14);
        CHECK(driver.enabledSleepCalls == 10);
        CHECK(driver.updateCalls == 10);
        CHECK(driver.disableDriverCalls == 0);
        CHECK(driver.markEndOfFrameCalls == 10);
        CHECK(driver.addedSleepUs == 120'000);
        CHECK(driver.driverEnabled);
        CHECK(!controller.IsSuspended());
        CHECK(controller.CurrentCallSpot() == Spot::SleepCall);
        CHECK(driver.infoSuspendedLogs == 0 && driver.infoResumedLogs == 0);

        // Phase B: external FG generating at N=1 (2x) or N=3 (4x) for 30 game frames while a concurrent
        // presenter worker presents (N + 1) frames per game frame.
        const uint32_t genGameFrames = 30;
        const float baseFps = 70.0f;
        const float outFps = baseFps * static_cast<float>(presentsPerGameFrame);
        CHECK(fgState.Report(&plugin, "WrongGPU", "Generating", "Generating", "DLSS FG", outFps, baseFps, true, 2000) ==
              Claim::Accepted);

        std::atomic<uint32_t> presenterPresents { 0 };
        std::atomic<uint32_t> presenterAllowedLimitFps { 0 };
        std::atomic<bool> presenterReady { false };

        std::thread presenterWorker([&]() {
            presenterReady.store(true, std::memory_order_release);
            for (uint32_t p = 0; p < genGameFrames * presentsPerGameFrame; ++p)
            {
                const uint64_t nowMs = 2000 + (p / presentsPerGameFrame) * 14;
                const auto act = fgState.Activity(nowMs);
                // Mirror InputCommon::update() on the presenter thread: query limiter only,
                // never invoke Anti-Lag 2 driver updates or sleeps.
                if (AntiLag2ExternalFgPacingController::CanLimitFps(true, act.generating))
                    presenterAllowedLimitFps.fetch_add(1, std::memory_order_relaxed);
                presenterPresents.fetch_add(1, std::memory_order_relaxed);
                if ((p & 3u) == 0u)
                    std::this_thread::yield();
            }
        });

        while (!presenterReady.load(std::memory_order_acquire))
            std::this_thread::yield();

        const uint32_t updatesBeforeGen = driver.updateCalls;
        const uint32_t sleepsBeforeGen = driver.enabledSleepCalls;
        const uint32_t marksBeforeGen = driver.markEndOfFrameCalls;
        const uint32_t asyncBeforeGen = driver.asyncFrameTypeCalls;
        const uint64_t sleepUsBeforeGen = driver.addedSleepUs;

        for (uint32_t f = 0; f < genGameFrames; ++f)
        {
            const uint64_t nowMs = 2000 + f * 14; // 2000..2406: fresh against report at t=2000
            runGameFrame(true, 0, nowMs);
            if ((f & 3u) == 0u)
                std::this_thread::yield();
        }
        presenterWorker.join();

        // Keep refreshing past the 500 ms window (t=2450 -> 2850): stays suspended with zero extra driver calls.
        CHECK(fgState.Report(&plugin, "WrongGPU", "Generating", "Generating", "DLSS FG", outFps, baseFps, true, 2450) ==
              Claim::Accepted);
        for (uint32_t f = 0; f < 10; ++f)
            runGameFrame(true, 0, 2450 + f * 40);

        CHECK(presenterPresents.load() == genGameFrames * presentsPerGameFrame);
        CHECK(presenterAllowedLimitFps.load() == 0);
        CHECK(driver.wrongThreadCalls.load() == 0);
        // Exactly one DisableDriver update on the first generating frame, zero on subsequent generating frames.
        CHECK(driver.updateCalls - updatesBeforeGen == 1);
        CHECK(driver.disableDriverCalls == 1);
        CHECK(driver.enabledSleepCalls == sleepsBeforeGen);
        CHECK(driver.addedSleepUs == sleepUsBeforeGen);
        CHECK(driver.markEndOfFrameCalls == marksBeforeGen);
        CHECK(driver.asyncFrameTypeCalls == asyncBeforeGen);
        CHECK(!driver.driverEnabled && driver.driverMaxFps == 0);
        CHECK(controller.IsSuspended());
        CHECK(controller.CurrentCallSpot() == Spot::SleepCall);
        CHECK(driver.infoSuspendedLogs == 1 && driver.lastInfoReason == Reason::Generating);
        CHECK(controller.Counters().suspensions == 1 && controller.Counters().resumes == 0 &&
              controller.Counters().driverFailures == 0);

        // Phase C: real-only transition immediately restores 1 sleep/game frame without double-sleeping,
        // logging INFO resume with reason "stopped".
        CHECK(fgState.Report(&plugin, "WrongGPU", "Real only", "Real only", "DLSS FG", 0.0f, 0.0f, false, 3000) ==
              Claim::Accepted);
        for (uint32_t f = 0; f < 5; ++f)
            runGameFrame(true, 0, 3000 + f * 14);
        CHECK(driver.enabledSleepCalls == sleepsBeforeGen + 5);
        CHECK(driver.markEndOfFrameCalls == marksBeforeGen + 5);
        CHECK(driver.driverEnabled);
        CHECK(!controller.IsSuspended());
        CHECK(controller.CurrentCallSpot() == Spot::SleepCall);
        CHECK(driver.infoResumedLogs == 1 && driver.lastInfoReason == Reason::Stopped);
        CHECK(controller.Counters().suspensions == 1 && controller.Counters().resumes == 1);

        // Phase D: second generating burst logs INFO suspend (within 8-transition budget), then stale report
        // (> 500 ms) automatically restores Anti-Lag 2 pacing with reason "stale report".
        CHECK(fgState.Report(&plugin, "WrongGPU", "Generating", "Generating", "DLSS FG", outFps, baseFps, true, 5000) ==
              Claim::Accepted);
        const uint32_t sleepsBeforeBurst2 = driver.enabledSleepCalls;
        const uint32_t updatesBeforeBurst2 = driver.updateCalls;
        for (uint32_t f = 0; f < 8; ++f)
            runGameFrame(true, 0, 5000 + f * 50); // fresh: 5000..5350 <= 5500
        CHECK(driver.updateCalls - updatesBeforeBurst2 == 1);
        CHECK(driver.disableDriverCalls == 2);
        CHECK(driver.enabledSleepCalls == sleepsBeforeBurst2);
        CHECK(controller.IsSuspended());
        CHECK(driver.infoSuspendedLogs == 2 && driver.lastInfoReason == Reason::Generating);

        // Stale (> 500 ms since report at t=5000): Activity(5501) sets generating==false, stale==true -> resumes.
        const auto staleAct = fgState.Activity(5501);
        CHECK(!staleAct.generating && staleAct.stale);
        for (uint32_t f = 0; f < 5; ++f)
            runGameFrame(true, 0, 5501 + f * 14);
        CHECK(driver.enabledSleepCalls == sleepsBeforeBurst2 + 5);
        CHECK(driver.driverEnabled);
        CHECK(!controller.IsSuspended());
        CHECK(driver.infoResumedLogs == 2 && driver.lastInfoReason == Reason::StaleReport);
        CHECK(controller.Counters().suspensions == 2 && controller.Counters().resumes == 2 &&
              controller.Counters().driverFailures == 0);
    }

    // Fallback gate details: disabled state never logs suspend, FPS cap clears on suspend and restores on resume,
    // and SimulationStart call spot suspends/resumes cleanly.
    {
        AntiLag2ExternalFgPacingController ctrl;
        const ExternalFrameGenerationActivity genAct { true, 2.0, false };
        const ExternalFrameGenerationActivity stopAct { false, 1.0, false };

        // User/game disabled while generating: no driver call, no suspend flag or log.
        auto p = ctrl.OnSleep(false, 0, genAct, 100);
        auto l = ctrl.CompleteUpdate(p, true, 100);
        CHECK(p.action == Action::Skip && l.kind == LogKind::None && !ctrl.IsSuspended());

        // User turns Reflex ON (or ForceEnable) while generating: enters suspended state, logs once, driver stays off.
        p = ctrl.OnSleep(true, 120, genAct, 200);
        l = ctrl.CompleteUpdate(p, true, 200);
        CHECK(p.action == Action::Skip && p.markSuspendedNoDriverCall && l.kind == LogKind::InfoSuspended &&
              l.reason == Reason::Generating && ctrl.IsSuspended() && !ctrl.DriverActive());

        // Generating stops -> restores enabled + maxFps = 120.
        p = ctrl.OnSleep(true, 120, stopAct, 300);
        l = ctrl.CompleteUpdate(p, true, 300);
        CHECK(p.action == Action::Pace && p.updateEnabled && p.updateMaxFps == 120 && l.kind == LogKind::InfoResumed &&
              l.reason == Reason::Stopped && !ctrl.IsSuspended() && ctrl.DriverActive());

        // Generating resumes -> clears both enabled and maxFps in one DisableDriver call, then skips.
        p = ctrl.OnSleep(true, 120, genAct, 400);
        l = ctrl.CompleteUpdate(p, true, 400);
        CHECK(p.action == Action::DisableDriver && !p.updateEnabled && p.updateMaxFps == 0 &&
              l.kind == LogKind::InfoSuspended && l.counters.suspensions == 2 && l.counters.resumes == 1);
        p = ctrl.OnSleep(true, 120, genAct, 414);
        l = ctrl.CompleteUpdate(p, true, 414);
        CHECK(p.action == Action::Skip && l.kind == LogKind::None);
    }

    // SimulationStart-only input (no Sleep calls): switches after 20 frames, suspends/resumes cleanly.
    {
        AntiLag2ExternalFgPacingController ctrl;
        const ExternalFrameGenerationActivity genAct { true, 2.0, false };
        const ExternalFrameGenerationActivity stopAct { false, 1.0, false };
        uint32_t paced = 0;
        for (uint32_t f = 0; f < 25; ++f)
        {
            auto p = ctrl.OnSimulationStart(true, 0, stopAct, 1000 + f * 14);
            ctrl.CompleteUpdate(p, true, 1000 + f * 14);
            if (p.action == Action::Pace && p.updateEnabled)
                ++paced;
        }
        CHECK(paced == 5 && ctrl.CurrentCallSpot() == Spot::SimulationStart);

        auto p = ctrl.OnSimulationStart(true, 0, genAct, 2000);
        auto l = ctrl.CompleteUpdate(p, true, 2000);
        CHECK(p.action == Action::DisableDriver && !p.updateEnabled && l.kind == LogKind::InfoSuspended &&
              ctrl.IsSuspended());
        p = ctrl.OnSimulationStart(true, 0, genAct, 2014);
        l = ctrl.CompleteUpdate(p, true, 2014);
        CHECK(p.action == Action::Skip && l.kind == LogKind::None && ctrl.IsSuspended());
        p = ctrl.OnSimulationStart(true, 0, stopAct, 2028);
        l = ctrl.CompleteUpdate(p, true, 2028);
        CHECK(p.action == Action::Pace && p.updateEnabled && l.kind == LogKind::InfoResumed && !ctrl.IsSuspended());
        CHECK(ctrl.CurrentCallSpot() == Spot::SimulationStart);
    }

    // Driver failure paths: truthful tracked state, warning log, bounded exponential retry
    // (250 ms -> 500 ms -> ... -> 5000 ms) with zero per-frame spam, and truthful recovery on retry success.
    {
        AntiLag2ExternalFgPacingController ctrl;
        const ExternalFrameGenerationActivity genAct { true, 2.0, false };
        const ExternalFrameGenerationActivity stopAct { false, 1.0, false };
        const ExternalFrameGenerationActivity staleAct { false, 1.0, true };

        // Start active in driver.
        auto p = ctrl.OnSleep(true, 0, stopAct, 1000);
        ctrl.CompleteUpdate(p, true, 1000);
        CHECK(ctrl.DriverActive() && !ctrl.IsSuspended());

        // DisableDriver fails at t=2000: driver stays truthfully active, NOT suspended, suspensions=0, failures=1.
        p = ctrl.OnSleep(true, 0, genAct, 2000);
        CHECK(p.action == Action::DisableDriver);
        auto l = ctrl.CompleteUpdate(p, false, 2000);
        CHECK(l.kind == LogKind::WarnDriverFailure && l.failedAction == Action::DisableDriver &&
              l.nextRetryDelayMs == 250 && ctrl.DriverActive() && !ctrl.IsSuspended() &&
              ctrl.Counters().suspensions == 0 && ctrl.Counters().driverFailures == 1);

        // During 250 ms backoff (t=2014..2249): skipped without calling driver or spamming warnings.
        for (uint64_t t = 2014; t < 2250; t += 14)
        {
            p = ctrl.OnSleep(true, 0, genAct, t);
            l = ctrl.CompleteUpdate(p, true, t);
            CHECK(p.action == Action::Skip && l.kind == LogKind::None);
        }

        // First retry at t=2250 fails again -> backoff doubles to 500 ms, failures=2, still active.
        p = ctrl.OnSleep(true, 0, genAct, 2250);
        CHECK(p.action == Action::DisableDriver);
        l = ctrl.CompleteUpdate(p, false, 2250);
        CHECK(l.kind == LogKind::WarnDriverFailure && l.nextRetryDelayMs == 500 && ctrl.DriverActive() &&
              !ctrl.IsSuspended() && ctrl.Counters().suspensions == 0 && ctrl.Counters().driverFailures == 2);

        // Backoff honored at t=2749, then retry succeeds at t=2750 -> confirmed suspended, suspensions=1.
        p = ctrl.OnSleep(true, 0, genAct, 2749);
        CHECK(p.action == Action::Skip);
        p = ctrl.OnSleep(true, 0, genAct, 2750);
        CHECK(p.action == Action::DisableDriver);
        l = ctrl.CompleteUpdate(p, true, 2750);
        CHECK(l.kind == LogKind::InfoSuspended && l.reason == Reason::Generating && !ctrl.DriverActive() &&
              ctrl.IsSuspended() && ctrl.Counters().suspensions == 1 && ctrl.Counters().driverFailures == 2);

        // Now report goes stale; restore Pace fails twice (250 ms, 500 ms) then succeeds.
        p = ctrl.OnSleep(true, 0, staleAct, 3500);
        CHECK(p.action == Action::Pace && p.updateEnabled);
        l = ctrl.CompleteUpdate(p, false, 3500);
        CHECK(l.kind == LogKind::WarnDriverFailure && l.failedAction == Action::Pace && l.nextRetryDelayMs == 250 &&
              !ctrl.DriverActive() && ctrl.IsSuspended() && ctrl.Counters().resumes == 0 &&
              ctrl.Counters().driverFailures == 3);

        // Skipped during 250 ms backoff, no per-frame spam.
        p = ctrl.OnSleep(true, 0, staleAct, 3600);
        l = ctrl.CompleteUpdate(p, true, 3600);
        CHECK(p.action == Action::Skip && l.kind == LogKind::None && ctrl.IsSuspended());

        // Retry at t=3750 fails -> 500 ms backoff; verify exponential cap reaches 5000 ms without overflow.
        uint64_t now = 3750;
        const uint64_t expectedDelays[] = { 500, 1000, 2000, 4000, 5000, 5000 };
        for (uint64_t expDelay : expectedDelays)
        {
            p = ctrl.OnSleep(true, 0, staleAct, now);
            CHECK(p.action == Action::Pace);
            l = ctrl.CompleteUpdate(p, false, now);
            CHECK(l.kind == LogKind::WarnDriverFailure && l.nextRetryDelayMs == expDelay && ctrl.IsSuspended());
            now += expDelay;
        }

        // Recovery at `now`: restore succeeds -> active, resumes=1, reason="stale report", failures preserved.
        p = ctrl.OnSleep(true, 0, staleAct, now);
        CHECK(p.action == Action::Pace && p.updateEnabled);
        l = ctrl.CompleteUpdate(p, true, now);
        CHECK(l.kind == LogKind::InfoResumed && l.reason == Reason::StaleReport && ctrl.DriverActive() &&
              !ctrl.IsSuspended() && ctrl.Counters().suspensions == 1 && ctrl.Counters().resumes == 1 &&
              ctrl.Counters().driverFailures == 9);
    }

    // Rate limiting: first 8 transitions emit direct INFO logs; further transitions within
    // 10 s are suppressed; at most one summary line per 10 s with exact counts, including steady-state flush.
    {
        AntiLag2ExternalFgPacingController ctrl;
        const ExternalFrameGenerationActivity genAct { true, 2.0, false };
        const ExternalFrameGenerationActivity stopAct { false, 1.0, false };

        // Start active in driver.
        auto p = ctrl.OnSleep(true, 0, stopAct, 1000);
        ctrl.CompleteUpdate(p, true, 1000);

        uint32_t directLogs = 0;
        uint32_t summaryLogs = 0;
        uint64_t now = 2000;

        // 4 full suspend/resume cycles = 8 transitions -> all 8 log directly at INFO.
        for (uint32_t cycle = 0; cycle < 4; ++cycle)
        {
            p = ctrl.OnSleep(true, 0, genAct, now);
            auto l = ctrl.CompleteUpdate(p, true, now);
            CHECK(l.kind == LogKind::InfoSuspended && l.reason == Reason::Generating);
            ++directLogs;
            now += 100;

            p = ctrl.OnSleep(true, 0, stopAct, now);
            l = ctrl.CompleteUpdate(p, true, now);
            CHECK(l.kind == LogKind::InfoResumed && l.reason == Reason::Stopped);
            ++directLogs;
            now += 100;
        }
        CHECK(directLogs == 8 && ctrl.Counters().suspensions == 4 && ctrl.Counters().resumes == 4);

        // Transitions 9..14 (3 more cycles = 6 transitions) within < 10 s of transition 8 (at t=2700):
        // all suppressed at INFO.
        for (uint32_t cycle = 0; cycle < 3; ++cycle)
        {
            p = ctrl.OnSleep(true, 0, genAct, now);
            auto l = ctrl.CompleteUpdate(p, true, now);
            CHECK(l.kind == LogKind::None);
            now += 100;

            p = ctrl.OnSleep(true, 0, stopAct, now);
            l = ctrl.CompleteUpdate(p, true, now);
            CHECK(l.kind == LogKind::None);
            now += 100;
        }
        CHECK(ctrl.Counters().suspensions == 7 && ctrl.Counters().resumes == 7);

        // Still before t = 2700 + 10000 = 12700 -> steady-state frame does not flush yet.
        p = ctrl.OnSleep(true, 0, stopAct, 12'699);
        auto l = ctrl.CompleteUpdate(p, true, 12'699);
        CHECK(l.kind == LogKind::None);

        // At t = 12700 (10 s after last INFO log): steady-state frame flushes one summary with 6 suppressed.
        p = ctrl.OnSleep(true, 0, stopAct, 12'700);
        l = ctrl.CompleteUpdate(p, true, 12'700);
        CHECK(l.kind == LogKind::InfoSummary && l.suppressedTransitions == 6 && !l.currentlySuspended &&
              l.reason == Reason::Stopped && l.counters.suspensions == 7 && l.counters.resumes == 7);
        ++summaryLogs;

        // Next frame at t = 12714 emits nothing (summary cleared).
        p = ctrl.OnSleep(true, 0, stopAct, 12'714);
        l = ctrl.CompleteUpdate(p, true, 12'714);
        CHECK(l.kind == LogKind::None);

        // Transition at t = 13000 (< 10 s after summary at 12700) is suppressed; transition at t = 22700
        // (>= 10 s later) emits one summary covering both transitions (suppressedTransitions == 2).
        p = ctrl.OnSleep(true, 0, genAct, 13'000);
        l = ctrl.CompleteUpdate(p, true, 13'000);
        CHECK(l.kind == LogKind::None);
        p = ctrl.OnSleep(true, 0, stopAct, 22'700);
        l = ctrl.CompleteUpdate(p, true, 22'700);
        CHECK(l.kind == LogKind::InfoSummary && l.suppressedTransitions == 2 && !l.currentlySuspended &&
              l.counters.suspensions == 8 && l.counters.resumes == 8);
        ++summaryLogs;
        CHECK(summaryLogs == 2);
    }

    // Pacing status and menu notice wording across generating, pending restore, failed restore retry, and recovery.
    {
        using State = AntiLag2PacingState;
        AntiLag2ExternalFgPacingController ctrl;
        const ExternalFrameGenerationActivity genAct { true, 2.0, false };
        const ExternalFrameGenerationActivity stopAct { false, 1.0, false };
        const ExternalFrameGenerationActivity staleAct { false, 1.0, true };

        CHECK(ctrl.PacingState() == State::Active && !ctrl.IsRestoreRetryPending());
        CHECK(FormatAntiLag2PausedNotice(ctrl.PacingState(), false, "WrongGPU FG", ctrl.Counters()).empty());

        // Activate driver, then fail DisableDriver: stays Active (not paused, not retrying restore).
        auto p = ctrl.OnSleep(true, 0, stopAct, 1000);
        ctrl.CompleteUpdate(p, true, 1000);
        p = ctrl.OnSleep(true, 0, genAct, 1100);
        ctrl.CompleteUpdate(p, false, 1100);
        CHECK(ctrl.PacingState() == State::Active && !ctrl.IsSuspended() && !ctrl.IsRestoreRetryPending());

        // Suspend succeeds: PausedForExternalFg with generating notice (and fallback name when empty/null).
        p = ctrl.OnSleep(true, 0, genAct, 1350);
        ctrl.CompleteUpdate(p, true, 1350);
        CHECK(ctrl.PacingState() == State::PausedForExternalFg && ctrl.IsSuspended() && !ctrl.IsRestoreRetryPending());
        const auto genNotice = FormatAntiLag2PausedNotice(ctrl.PacingState(), true, "WrongGPU FG", ctrl.Counters());
        CHECK(genNotice.find("while WrongGPU FG is generating") != std::string::npos &&
              genNotice.find("(suspensions: 1, resumes: 0, failures: 1).") != std::string::npos);
        const auto fallbackNotice = FormatAntiLag2PausedNotice(ctrl.PacingState(), true, nullptr, ctrl.Counters());
        CHECK(fallbackNotice.find("while external frame generation is generating") != std::string::npos);

        // If report has stopped/expired before game-thread restore runs, notice does not claim "is generating".
        const auto pendingNotice = FormatAntiLag2PausedNotice(ctrl.PacingState(), false, "WrongGPU FG", ctrl.Counters());
        CHECK(pendingNotice.find("is generating") == std::string::npos &&
              pendingNotice.find("still paused pending driver restore") != std::string::npos);

        // Report stops and driver restore fails: stays Paused and enters PausedRetryingRestore.
        p = ctrl.OnSleep(true, 0, stopAct, 2000);
        CHECK(p.action == Action::Pace && p.updateEnabled);
        ctrl.CompleteUpdate(p, false, 2000);
        CHECK(ctrl.PacingState() == State::PausedRetryingRestore && ctrl.IsSuspended() && ctrl.IsRestoreRetryPending());
        const auto retryNotice = FormatAntiLag2PausedNotice(ctrl.PacingState(), false, "WrongGPU FG", ctrl.Counters());
        CHECK(retryNotice.find("is generating") == std::string::npos &&
              retryNotice.find("still paused while driver restore retries") != std::string::npos &&
              retryNotice.find("(suspensions: 1, resumes: 0, failures: 2).") != std::string::npos);

        // Backoff skip frames keep PausedRetryingRestore intact.
        p = ctrl.OnSleep(true, 0, stopAct, 2100);
        CHECK(p.action == Action::Skip);
        ctrl.CompleteUpdate(p, true, 2100);
        CHECK(ctrl.PacingState() == State::PausedRetryingRestore && ctrl.IsRestoreRetryPending());

        // If external FG starts generating again before restore succeeds, retry backoff clears back to PausedForExternalFg.
        p = ctrl.OnSleep(true, 0, genAct, 2150);
        CHECK(p.action == Action::Skip);
        ctrl.CompleteUpdate(p, true, 2150);
        CHECK(ctrl.PacingState() == State::PausedForExternalFg && ctrl.IsSuspended() && !ctrl.IsRestoreRetryPending());

        // Report expires (stale) and restore fails -> PausedRetryingRestore again; notice reflects retry, not generating.
        p = ctrl.OnSleep(true, 0, staleAct, 3000);
        CHECK(p.action == Action::Pace && p.updateEnabled);
        ctrl.CompleteUpdate(p, false, 3000);
        CHECK(ctrl.PacingState() == State::PausedRetryingRestore && ctrl.IsSuspended() && ctrl.IsRestoreRetryPending());
        const auto staleRetryNotice =
            FormatAntiLag2PausedNotice(ctrl.PacingState(), false, "WrongGPU FG", ctrl.Counters());
        CHECK(staleRetryNotice.find("is generating") == std::string::npos &&
              staleRetryNotice.find("still paused while driver restore retries") != std::string::npos);

        // Restore retry succeeds -> Active, notice empty.
        p = ctrl.OnSleep(true, 0, staleAct, 3250);
        CHECK(p.action == Action::Pace && p.updateEnabled);
        ctrl.CompleteUpdate(p, true, 3250);
        CHECK(ctrl.PacingState() == State::Active && !ctrl.IsSuspended() && !ctrl.IsRestoreRetryPending());
        CHECK(FormatAntiLag2PausedNotice(ctrl.PacingState(), false, "WrongGPU FG", ctrl.Counters()).empty());

        // Reset() while PausedRetryingRestore returns to Active.
        p = ctrl.OnSleep(true, 0, genAct, 4000);
        ctrl.CompleteUpdate(p, true, 4000);
        p = ctrl.OnSleep(true, 0, stopAct, 4100);
        ctrl.CompleteUpdate(p, false, 4100);
        CHECK(ctrl.PacingState() == State::PausedRetryingRestore);
        ctrl.Reset();
        CHECK(ctrl.PacingState() == State::Active && !ctrl.IsSuspended() && !ctrl.IsRestoreRetryPending());
    }
}

int main()
{
    TestExternalFrameGeneration();
    TestAntiLag2ExternalFgPacing();
    // 1: this model runs from now on: recreate, also when the entry was already selected
    auto a = OnVersionSelected(2, 2, 1);
    CHECK(a.setIndex && a.recreate && !a.notSaved);
    a = OnVersionSelected(0, 2, 1);
    CHECK(a.setIndex && a.recreate && !a.notSaved);
    // 0: as before: a new entry recreates, the entry already selected does nothing
    a = OnVersionSelected(0, 2, 0);
    CHECK(a.setIndex && a.recreate && !a.notSaved);
    a = OnVersionSelected(2, 2, 0);
    CHECK(!a.setIndex && !a.recreate && !a.notSaved);
    // negative: not saved: nothing changes (no new index, no recreate), the player is told
    for (int32_t r : { -1, -2, -3 })
    {
        a = OnVersionSelected(0, 2, r);
        CHECK(!a.setIndex && !a.recreate && a.notSaved);
        a = OnVersionSelected(2, 2, r);
        CHECK(!a.setIndex && !a.recreate && a.notSaved);
    }

    // the export: called when found, 0 without it
    CHECK(CallHostSelected([]() -> PfnHostSelected { return nullptr; }, 7) == 0);
    CHECK(CallHostSelected([]() -> PfnHostSelected { return &FakeHostSelected; }, 7) == 1 && g_lastVersion == 7);
    CHECK(CallHostSelected([]() -> PfnHostSelected { return &FakeHostSelected; }, 9) == -1 && g_lastVersion == 9);

    // the names WrongGPU's dll lists
    CHECK(ModelOfName("WrongGPU Model K##3.1.0") == 'K' && ModelOfName("WrongGPU Model M") == 'M');
    CHECK(ModelOfName("WrongGPU Model Q") == 0 && ModelOfName("FSR 3.1.4") == 0 && ModelOfName(nullptr) == 0);
    CHECK(ModelOfName("WrongGPU Model LX") == 0);

    // the list order against wg_model_entries.h: M, then K, then L, as each build lists them (AMD's versions follow)
    CHECK(ListOrderMatches({ "WrongGPU Model M##3.1.0", "WrongGPU Model K##3.1.0", "WrongGPU Model L##3.1.0", "3.1.5" }));
    CHECK(ListOrderMatches({ "WrongGPU Model M##3.1.0", "WrongGPU Model L##3.1.0", "3.1.5", "2.3.4" }));
    CHECK(ListOrderMatches({ "WrongGPU Model M##3.1.0", "WrongGPU Model K##3.1.0" }));
    CHECK(ListOrderMatches({ "FSR 3.1.4", "FSR 2.3.4" }));  // not WrongGPU's dll
    CHECK(!ListOrderMatches({ "WrongGPU Model K##3.1.0", "WrongGPU Model M##3.1.0" }));
    CHECK(!ListOrderMatches({ "WrongGPU Model M##3.1.0", "WrongGPU Model L##3.1.0", "WrongGPU Model K##3.1.0" }));
    CHECK(!ListOrderMatches({ "3.1.5", "WrongGPU Model M##3.1.0" }));

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
