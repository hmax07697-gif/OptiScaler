#pragma once

#include <d3d12.h>
#include <dxgi1_6.h>
#include <dcomp.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

// Shows the newest finished game frame on every display refresh, warped again each time, in a click-through overlay
// over the game's window. The game keeps rendering and presenting to its own swapchain underneath.
//
// Game thread: Capture copies the frame's images into a slot, Publish signals once that list is on the queue.
// Presenter thread: owns the window, the swapchain and a queue of its own. It only takes slots the GPU has finished,
// so it never waits for the game.
class AsyncPresenter_Dx12
{
  public:
    static constexpr int SlotCount = 4;

    enum Image
    {
        Color,
        Hudless,
        Depth,
        Velocity,
        ImageCount
    };

    struct Source
    {
        ID3D12Resource* resource = nullptr;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };

    struct Frame
    {
        int slot = 0;
        ID3D12Resource* images[ImageCount] = {}; // in D3D12_RESOURCE_STATE_COMMON, missing ones are null
    };

    // Runs on the presenter thread. Records the warp and returns the result in COPY_SOURCE, null shows the frame as it is
    using WarpFn = std::function<ID3D12Resource*(ID3D12GraphicsCommandList*, const Frame&, bool newFrame)>;

    AsyncPresenter_Dx12(ID3D12Device* device, HWND gameWindow, WarpFn warp);
    ~AsyncPresenter_Dx12();

    AsyncPresenter_Dx12(const AsyncPresenter_Dx12&) = delete;
    AsyncPresenter_Dx12& operator=(const AsyncPresenter_Dx12&) = delete;

    // Records the copies into cmdList, returns the slot or -1. images[Color] is required
    int Capture(ID3D12CommandQueue* gameQueue, ID3D12GraphicsCommandList* cmdList, const Source (&images)[ImageCount],
                DXGI_COLOR_SPACE_TYPE colorSpace);

    // After the list of Capture was executed on gameQueue
    void Publish(ID3D12CommandQueue* gameQueue, int slot);

    bool Failed() const { return _failed; }

    // Presents per second of the overlay, 0 while it's hidden
    static float PresentRate() { return _presentRate; }

  private:
    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    static constexpr int InFlight = 2;
    static constexpr UINT BufferCount = 3;

    struct Slot
    {
        ComPtr<ID3D12Resource> images[ImageCount];
        bool used[ImageCount] = {};
        uint64_t gameValue = 0;    // game fence value once published, 0 = not to be shown
        uint64_t writtenValue = 0; // last published value, kept while the slot is rewritten
        uint64_t lastRead = 0;     // present fence value of the last list that reads it
        DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_CUSTOM;
    };

    ComPtr<ID3D12Device> _device;
    HWND _gameWindow = nullptr;
    WarpFn _warp;

    Slot _slots[SlotCount];
    std::mutex _slotMutex;
    int _showing = -1;

    ComPtr<ID3D12Fence> _gameFence;
    ComPtr<ID3D12Fence> _presentFence;
    std::atomic<uint64_t> _gameValue = 0;
    uint64_t _presentValue = 0;

    // Presenter thread only
    HWND _window = nullptr;
    ComPtr<ID3D12CommandQueue> _queue;
    ComPtr<ID3D12CommandAllocator> _allocators[InFlight];
    ComPtr<ID3D12GraphicsCommandList> _list;
    uint64_t _allocatorValues[InFlight] = {};
    ComPtr<IDXGISwapChain3> _swapChain;
    HANDLE _waitable = nullptr;
    ComPtr<IDCompositionDevice> _dcomp;
    ComPtr<IDCompositionTarget> _target;
    ComPtr<IDCompositionVisual> _visual;
    HANDLE _fenceEvent = nullptr;
    UINT _width = 0;
    UINT _height = 0;
    DXGI_FORMAT _format = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE _colorSpace = DXGI_COLOR_SPACE_CUSTOM;
    RECT _placed = {};
    bool _visible = false;
    bool _canPresent = false;

    std::atomic<bool> _stop = false;
    std::atomic<bool> _failed = false;
    std::thread _thread;

    static inline std::atomic<float> _presentRate = 0.0f;

    void Run();
    bool CreateDeviceObjects();
    bool EnsureSwapChain(ID3D12Resource* color, DXGI_COLOR_SPACE_TYPE colorSpace);
    void DestroySwapChain();
    void Place();
    void Hide();
    bool GameInFront() const;
    void WaitFence(ID3D12Fence* fence, uint64_t value);
    void Fail(const char* what, HRESULT result);
};
