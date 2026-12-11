#include "pch.h"
#include "ll_antilag2.h"
#include <nvapi/fakenvapi/log.h>
#include <hooks/Amdxc64_Hooks.h>
#include <plugins/PluginApi.h>

unsigned int AntiLag2::desired_max_fps() const
{
    const uint32_t intervalUs = minimum_interval_us.load(std::memory_order_acquire);
    return intervalUs > 0 ? static_cast<unsigned int>(std::round(1000000.0f / intervalUs)) : 0u;
}

HRESULT AntiLag2::execute_pacing_plan(const AntiLag2ExternalFgPacingController::SleepPlan& plan, uint64_t nowMs)
{
    if (!plan.activeCallSpot)
        return S_OK;

    HRESULT result = S_OK;
    bool driverSucceeded = true;

    if (plan.action != AntiLag2ExternalFgPacingController::UpdateAction::Skip)
    {
        if (dx12_ctx.m_pAntiLagAPI)
        {
            const bool prevEnabled = dx12_ctx.m_enabled;
            const unsigned int prevMaxFps = dx12_ctx.m_maxFPS;
            result = AMD::AntiLag2DX12::Update(&dx12_ctx, plan.updateEnabled, plan.updateMaxFps);
            driverSucceeded = SUCCEEDED(result);
            if (!driverSucceeded)
            {
                // Restore cached SDK context fields so the next bounded retry re-sends APIData_v1.
                dx12_ctx.m_enabled = prevEnabled;
                dx12_ctx.m_maxFPS = prevMaxFps;
            }
        }
        else if (dx11_ctx.m_pAntiLagAPI)
        {
            const bool prevEnabled = dx11_ctx.m_enabled;
            const unsigned int prevMaxFps = dx11_ctx.m_maxFPS;
            result = AMD::AntiLag2DX11::Update(&dx11_ctx, plan.updateEnabled, plan.updateMaxFps);
            driverSucceeded = SUCCEEDED(result);
            if (!driverSucceeded)
            {
                dx11_ctx.m_enabled = prevEnabled;
                dx11_ctx.m_maxFPS = prevMaxFps;
            }
        }
        else
        {
            result = E_NOINTERFACE;
            driverSucceeded = false;
        }

        LOG_TRACE_LOWLATENCY("FSR Anti-Lag 2.0 Call Spot: {} (action: {}, enabled: {}, max_fps: {}, hr: {:X})",
                             current_call_spot == CallSpot::SimulationStart ? "SimulationStart" : "SleepCall",
                             plan.action == AntiLag2ExternalFgPacingController::UpdateAction::DisableDriver
                                 ? "DisableDriver"
                                 : "Pace",
                             plan.updateEnabled, plan.updateMaxFps, static_cast<uint32_t>(result));
    }

    const auto log = pacing_controller.CompleteUpdate(plan, driverSucceeded, nowMs);

    using LogKind = AntiLag2ExternalFgPacingController::TransitionLogKind;
    switch (log.kind)
    {
    case LogKind::InfoSuspended:
        LOG_INFO("FSR Anti-Lag 2.0 pacing suspended (reason: {}, suspensions={}, resumes={}, driver_failures={})",
                 AntiLag2TransitionReasonName(log.reason), log.counters.suspensions, log.counters.resumes,
                 log.counters.driverFailures);
        break;

    case LogKind::InfoResumed:
        LOG_INFO("FSR Anti-Lag 2.0 pacing resumed (reason: {}, suspensions={}, resumes={}, driver_failures={})",
                 AntiLag2TransitionReasonName(log.reason), log.counters.suspensions, log.counters.resumes,
                 log.counters.driverFailures);
        break;

    case LogKind::InfoSummary:
        LOG_INFO("FSR Anti-Lag 2.0 pacing transition summary (state: {}, last_reason: {}, suppressed={}, "
                 "suspensions={}, resumes={}, driver_failures={})",
                 log.currentlySuspended ? "suspended" : "active", AntiLag2TransitionReasonName(log.reason),
                 log.suppressedTransitions, log.counters.suspensions, log.counters.resumes,
                 log.counters.driverFailures);
        break;

    case LogKind::WarnDriverFailure:
        LOG_WARN("FSR Anti-Lag 2.0 driver update failed (action: {}, reason: {}, hr: {:X}, retry_in_ms={}, "
                 "suspensions={}, resumes={}, driver_failures={})",
                 log.failedAction == AntiLag2ExternalFgPacingController::UpdateAction::DisableDriver ? "disable"
                                                                                                     : "restore/pace",
                 AntiLag2TransitionReasonName(log.reason), static_cast<uint32_t>(result), log.nextRetryDelayMs,
                 log.counters.suspensions, log.counters.resumes, log.counters.driverFailures);
        break;

    case LogKind::None:
    default:
        break;
    }

    return result;
}

// HACK: To make AL2 somewhat work with MFG
void AntiLag2::set_fg_type(bool interpolated, uint64_t frame_id)
{
    const bool afterGenerated = std::exchange(previous_interpolated, interpolated);

    if (afterGenerated || interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, true);

    if (afterGenerated || !interpolated)
        AMD::AntiLag2DX12::SetFrameGenFrameType(&dx12_ctx, false);
}

bool AntiLag2::init(IUnknown* pDevice)
{
    if (!dx12_ctx.m_pAntiLagAPI && !dx11_ctx.m_pAntiLagAPI && pDevice)
    {
        // Specifically for Linux where the amdxc64.dll may not be loaded yet
        {
            std::scoped_lock lock(amdxc64_load_mutex);
            LoadLibraryA("amdxc64.dll");
            amdxc64_load_times++;
        }

        HRESULT hr = pDevice->QueryInterface(__uuidof(ID3D12Device), reinterpret_cast<void**>(&dx12_device));
        if (hr == S_OK)
        {
            Amdxc64Hooks::giveGameAl2Proxy = false;
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX12::Initialize(&dx12_ctx, dx12_device);
            Amdxc64Hooks::giveGameAl2Proxy = true;
            if (init_return == S_OK)
            {
                pacing_controller.Reset();
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX12 initialization failed");
                dx12_device->Release();
                dx12_device = nullptr;
            }
        }
        else
        {
            // dxvk + windows, antilag2 dx11 calls vkCreateDevice late and kills the overlay
            ScopedSkipVulkanHooks skipVulkanHooks {};
            HRESULT init_return = AMD::AntiLag2DX11::Initialize(&dx11_ctx);
            if (init_return == S_OK)
            {
                pacing_controller.Reset();
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialized");
                return true;
            }
            else
            {
                LOG_INFO("FSR Anti-Lag 2.0 DX11 initialization failed");
            }
        }
    }
    else
    {
        LOG_WARN("Initialization of FSR Anti-Lag 2.0 was attempted while the context is not null");
    }

    return false;
}

void AntiLag2::deinit()
{
    if (dx12_ctx.m_pAntiLagAPI)
    {
        // WAR for AL2 not deiniting properly when it's enabled
        AMD::AntiLag2DX12::Update(&dx12_ctx, false, 0);

        if (!AMD::AntiLag2DX12::DeInitialize(&dx12_ctx))
            LOG_INFO("FSR Anti-Lag 2.0 DX12 deinitialized");
    }

    // Held while the context lives
    if (dx12_device != nullptr)
    {
        dx12_device->Release();
        dx12_device = nullptr;
    }

    if (dx11_ctx.m_pAntiLagAPI && !AMD::AntiLag2DX11::DeInitialize(&dx11_ctx))
        LOG_INFO("FSR Anti-Lag 2.0 DX11 deinitialized");

    // AntiLag 2 calls run in amdxc64, unloaded only after them
    {
        std::scoped_lock lock(amdxc64_load_mutex);

        const auto module = GetModuleHandleA("amdxc64.dll");
        for (uint64_t i = 0; i < amdxc64_load_times; i++)
            FreeLibrary(module);

        amdxc64_load_times = 0;
    }
    pacing_controller.Reset();
}

void* AntiLag2::get_tech_context()
{
    if (dx12_ctx.m_pAntiLagAPI)
        return &dx12_ctx;
    else if (dx11_ctx.m_pAntiLagAPI)
        return &dx11_ctx;

    return nullptr;
}

void AntiLag2::get_sleep_status(SleepParams* sleep_params)
{
    sleep_params->low_latency_enabled = is_enabled();
    sleep_params->fullscreen_vrr = true;
    sleep_params->control_panel_vsync_override = false;
}

void AntiLag2::set_sleep_mode(SleepMode* sleep_mode)
{
    // UNUSED:
    // low_latency_boost
    // use_markers_to_optimize

    al2_low_latency_enabled.store(sleep_mode->low_latency_enabled, std::memory_order_release);
    minimum_interval_us.store(
        sleep_mode->minimum_interval_us,
        std::memory_order_release); // don't convert to fps due to fg fps limit fallback using intervals
}

void AntiLag2::sleep(std::optional<uint32_t> frame_id)
{
    const auto externalFg = PluginApi::ExternalFrameGeneration();
    const uint64_t nowMs = GetTickCount64();
    const auto plan = pacing_controller.OnSleep(is_enabled(), desired_max_fps(), externalFg, nowMs);
    current_call_spot =
        pacing_controller.CurrentCallSpot() == AntiLag2ExternalFgPacingController::CallSpot::SimulationStart
            ? CallSpot::SimulationStart
            : CallSpot::SleepCall;
    execute_pacing_plan(plan, nowMs);
}

void AntiLag2::set_marker(IUnknown* pDevice, const MarkerParams& marker_params)
{
    switch (marker_params.marker_type)
    {
    case MarkerType::SIMULATION_START:
    {
        const auto externalFg = PluginApi::ExternalFrameGeneration();
        const uint64_t nowMs = GetTickCount64();
        const auto plan = pacing_controller.OnSimulationStart(is_enabled(), desired_max_fps(), externalFg, nowMs);
        current_call_spot =
            pacing_controller.CurrentCallSpot() == AntiLag2ExternalFgPacingController::CallSpot::SimulationStart
                ? CallSpot::SimulationStart
                : CallSpot::SleepCall;
        execute_pacing_plan(plan, nowMs);
        break;
    }

    case MarkerType::PRESENT_START:
        if (AntiLag2ExternalFgPacingController::ShouldMarkEndOfFrame(PluginApi::ExternalFrameGeneration().generating))
            AMD::AntiLag2DX12::MarkEndOfFrameRendering(&dx12_ctx);
        break;
    }
}

void AntiLag2::set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params)
{
    if (marker_params.marker_type == MarkerType::OUT_OF_BAND_PRESENT_START)
    {
        if (!AntiLag2ExternalFgPacingController::ShouldForwardAsyncFrameType(
                PluginApi::ExternalFrameGeneration().generating))
        {
            return;
        }

        // A present with the previous one's frame id is a generated frame
        set_fg_type(marker_params.interpolated.value_or(previous_oob_frame_id == marker_params.frame_id),
                    marker_params.frame_id);
        previous_oob_frame_id = marker_params.frame_id;
    }
}
