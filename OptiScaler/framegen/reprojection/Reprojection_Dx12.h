#pragma once

#include <framegen/IFGFeature_Dx12.h>
#include <shaders/reproject/CameraGate_Dx12.h>
#include "AsyncPresenter_Dx12.h"

class Reprojection_Dx12 : public virtual IFGFeature_Dx12
{
    std::unique_ptr<CameraGate_Dx12> _cameraGate;

    // Async warp: the presenter's thread records the warp, so _reproject is shared with it
    std::unique_ptr<AsyncPresenter_Dx12> _async;
    std::mutex _reprojectMutex;
    ReprojectionParams _asyncParams[AsyncPresenter_Dx12::SlotCount] {};
    bool _asyncWarp[AsyncPresenter_Dx12::SlotCount] {};
    bool _asyncPrepared = false; // presenter thread only
    int _asyncSlot = -1;         // captured, published once its list is on the queue

    bool CaptureAsync(ID3D12GraphicsCommandList* cmdList,
                      const AsyncPresenter_Dx12::Source (&images)[AsyncPresenter_Dx12::ImageCount]);
    ID3D12Resource* WarpAsync(ID3D12GraphicsCommandList* cmdList, const AsyncPresenter_Dx12::Frame& frame,
                              bool newFrame);

  protected:
    void ReleaseObjects() override final;
    void CreateObjects(ID3D12Device* InDevice) override final;

  public:
    // IFGFeature
    const char* Name() override final { return "Reprojection"; };
    feature_version Version() override final { return { 0, 0, 1 }; };
    HWND Hwnd() override final { return _hwnd; };

    // IFGFeature_Dx12
    bool CreateSwapchainInternal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, DXGI_SWAP_CHAIN_DESC* desc,
                                 IDXGISwapChain** swapChain) override final;
    bool CreateSwapchain1Internal(IDXGIFactory* factory, ID3D12CommandQueue* cmdQueue, HWND hwnd,
                                  DXGI_SWAP_CHAIN_DESC1* desc, DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
                                  IDXGISwapChain1** swapChain) override final;

    bool ReleaseSwapchain(HWND hwnd) override final;

    void CreateContext(ID3D12Device* device, FG_Constants& fgConstants) override final;
    void Activate() override final;
    void Deactivate() override final;
    void DestroyFGContext() override final;
    bool Shutdown() override final;

    void EvaluateState(ID3D12Device* device, FG_Constants& fgConstants) override final;

    bool Present() override final;

    bool SetResource(Dx12Resource* inputResource) override final;
    void SetCommandQueue(FG_ResourceType type, ID3D12CommandQueue* queue) override final;

    void* FrameGenerationContext() override final;
    void* SwapchainContext() override final;

    std::optional<double> ReadGpuTime(void* commandQueue) override final;

    Reprojection_Dx12() : IFGFeature_Dx12(), IFGFeature() { _framesToInterpolate = 0; }

    ~Reprojection_Dx12() { _async.reset(); };

    // Inherited via IFGFeature_Dx12
    bool SetInterpolatedFrameCount(UINT interpolatedFrameCount) override { return true; };
    bool HasReprojection() override final { return true; };
};
