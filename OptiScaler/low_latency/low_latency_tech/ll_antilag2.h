#pragma once

#include "low_latency_tech.h"

#include <atomic>
#include <plugins/ExternalFrameGeneration.h>

#include <ffx_antilag2_dx12.h>
#include <ffx_antilag2_dx11.h>

class AntiLag2 : public LowLatencyTech
{
  private:
    AMD::AntiLag2DX12::Context dx12_ctx = {};
    AMD::AntiLag2DX11::Context dx11_ctx = {};
    ID3D12Device* dx12_device = nullptr;

    std::mutex amdxc64_load_mutex;
    uint64_t amdxc64_load_times = 0;

    std::atomic<uint32_t> minimum_interval_us { 0 };
    std::atomic<bool> al2_low_latency_enabled { false };
    std::atomic<ForceReflex> al2_low_latency_override { ForceReflex::InGame };

    AntiLag2ExternalFgPacingController pacing_controller {};

    uint64_t previous_oob_frame_id = INVALID_ID;
    bool previous_interpolated = false;

    unsigned int desired_max_fps() const;
    HRESULT execute_pacing_plan(const AntiLag2ExternalFgPacingController::SleepPlan& plan, uint64_t nowMs);

  public:
    AntiLag2() : LowLatencyTech() {}

    // From LowLatencyTech
    bool init(IUnknown* pDevice) override;
    void deinit() override;

    LowLatencyMode get_mode() override { return LowLatencyMode::AntiLag2; };
    void* get_tech_context() override;
    void set_fg_type(bool interpolated, uint64_t frame_id) override;
    void set_low_latency_override(ForceReflex low_latency_override) override
    {
        al2_low_latency_override.store(low_latency_override, std::memory_order_release);
    };
    void set_effective_fg_state(bool effective_fg_state) override { this->effective_fg_state = effective_fg_state; };

    bool is_enabled() override
    {
        const auto overrideMode = al2_low_latency_override.load(std::memory_order_acquire);
        return overrideMode != ForceReflex::InGame ? overrideMode == ForceReflex::ForceEnable
                                                   : al2_low_latency_enabled.load(std::memory_order_acquire);
    };

    bool is_pacing_suspended() const { return pacing_controller.IsSuspended(); }
    AntiLag2PacingState pacing_state() const { return pacing_controller.PacingState(); }
    AntiLag2PacingCounters pacing_counters() const { return pacing_controller.Counters(); }

    void get_sleep_status(SleepParams* sleep_params) override;
    void set_sleep_mode(SleepMode* sleep_mode) override;
    void sleep(std::optional<uint32_t> frame_id) override;
    void set_marker(IUnknown* pDevice, const MarkerParams& marker_params) override;
    void set_async_marker(IUnknown* pCommandQueue, const MarkerParams& marker_params) override;
};
