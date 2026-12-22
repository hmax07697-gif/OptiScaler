#include "pch.h"
#include "AsyncPresenter_Dx12.h"

#include <proxies/Dxgi_Proxy.h>

#include <chrono>

#pragma comment(lib, "dcomp.lib")

using namespace std::chrono;

// Without a new frame for this long (pause, loading screen, reprojection off) the overlay goes away
static constexpr auto StaleAfter = milliseconds(250);

static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                       D3D12_RESOURCE_STATES after)
{
    if (before == after)
        return;

    D3D12_RESOURCE_BARRIER barrier {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    list->ResourceBarrier(1, &barrier);
}

// Flip model swapchains take no sRGB formats
static DXGI_FORMAT SwapChainFormat(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return format;
    }
}

static bool SameDesc(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b)
{
    return a.Width == b.Width && a.Height == b.Height && a.Format == b.Format && a.Flags == b.Flags &&
           a.MipLevels == b.MipLevels && a.DepthOrArraySize == b.DepthOrArraySize;
}

AsyncPresenter_Dx12::AsyncPresenter_Dx12(ID3D12Device* device, HWND gameWindow, WarpFn warp)
    : _device(device), _gameWindow(gameWindow), _warp(std::move(warp))
{
    auto result = _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_gameFence));

    if (SUCCEEDED(result))
        result = _device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_presentFence));

    if (FAILED(result))
    {
        Fail("CreateFence", result);
        return;
    }

    _thread = std::thread(&AsyncPresenter_Dx12::Run, this);
}

AsyncPresenter_Dx12::~AsyncPresenter_Dx12()
{
    _stop = true;

    if (_thread.joinable())
        _thread.join();

    // The game queue may still have copies into the slots
    _fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (_gameFence != nullptr)
        WaitFence(_gameFence.Get(), _gameValue);

    if (_fenceEvent != nullptr)
        CloseHandle(_fenceEvent);
}

void AsyncPresenter_Dx12::Fail(const char* what, HRESULT result)
{
    LOG_ERROR("Async warp: {} failed: {:X}", what, (UINT) result);
    _failed = true;
}

void AsyncPresenter_Dx12::WaitFence(ID3D12Fence* fence, uint64_t value)
{
    if (fence->GetCompletedValue() >= value)
        return;

    // A lost device or a queue that never runs must not hang the game
    if (_fenceEvent != nullptr && SUCCEEDED(fence->SetEventOnCompletion(value, _fenceEvent)))
        WaitForSingleObject(_fenceEvent, 1000);
}

int AsyncPresenter_Dx12::Capture(ID3D12CommandQueue* gameQueue, ID3D12GraphicsCommandList* cmdList,
                                 const Source (&images)[ImageCount], DXGI_COLOR_SPACE_TYPE colorSpace)
{
    if (_failed || gameQueue == nullptr || cmdList == nullptr || images[Color].resource == nullptr)
        return -1;

    int index = -1;
    uint64_t lastRead = 0;
    {
        std::lock_guard lock(_slotMutex);

        // The oldest one that isn't on screen
        for (int i = 0; i < SlotCount; i++)
        {
            if (i != _showing && (index < 0 || _slots[i].gameValue < _slots[index].gameValue))
                index = i;
        }

        _slots[index].gameValue = 0;
        lastRead = _slots[index].lastRead;
    }

    auto& slot = _slots[index];
    slot.colorSpace = colorSpace;

    if (_presentFence->GetCompletedValue() < lastRead)
        gameQueue->Wait(_presentFence.Get(), lastRead);

    for (int i = 0; i < ImageCount; i++)
    {
        auto source = images[i].resource;
        slot.used[i] = source != nullptr;

        if (source == nullptr)
            continue;

        const auto desc = source->GetDesc();

        if (slot.images[i] == nullptr || !SameDesc(slot.images[i]->GetDesc(), desc))
        {
            // Only on a size or format change. Nothing may still use the old one when it's released
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

            if (event != nullptr)
            {
                if (SUCCEEDED(_presentFence->SetEventOnCompletion(lastRead, event)))
                    WaitForSingleObject(event, 1000);

                if (SUCCEEDED(_gameFence->SetEventOnCompletion(slot.writtenValue, event)))
                    WaitForSingleObject(event, 1000);

                CloseHandle(event);
            }

            D3D12_HEAP_PROPERTIES heap {};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            slot.images[i].Reset();

            auto result = _device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                           IID_PPV_ARGS(&slot.images[i]));

            if (FAILED(result))
            {
                Fail("CreateCommittedResource", result);
                return -1;
            }
        }

        auto copy = slot.images[i].Get();
        Transition(cmdList, source, images[i].state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(cmdList, copy, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        cmdList->CopyResource(copy, source);
        Transition(cmdList, copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        Transition(cmdList, source, D3D12_RESOURCE_STATE_COPY_SOURCE, images[i].state);
    }

    return index;
}

void AsyncPresenter_Dx12::Publish(ID3D12CommandQueue* gameQueue, int slot)
{
    if (slot < 0 || slot >= SlotCount || gameQueue == nullptr)
        return;

    const uint64_t value = ++_gameValue;
    gameQueue->Signal(_gameFence.Get(), value);

    std::lock_guard lock(_slotMutex);
    _slots[slot].gameValue = value;
    _slots[slot].writtenValue = value;
}

bool AsyncPresenter_Dx12::GameInFront() const
{
    if (!IsWindowVisible(_gameWindow) || IsIconic(_gameWindow))
        return false;

    DWORD process = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &process);
    return process == GetCurrentProcessId();
}

bool AsyncPresenter_Dx12::CreateDeviceObjects()
{
    D3D12_COMMAND_QUEUE_DESC queueDesc {};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;

    auto result = _device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&_queue));

    for (int i = 0; i < InFlight && SUCCEEDED(result); i++)
        result = _device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&_allocators[i]));

    if (SUCCEEDED(result))
        result = _device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _allocators[0].Get(), nullptr,
                                            IID_PPV_ARGS(&_list));

    if (FAILED(result))
    {
        Fail("Creating the queue", result);
        return false;
    }

    _list->Close();
    return true;
}

void AsyncPresenter_Dx12::DestroySwapChain()
{
    WaitFence(_presentFence.Get(), _presentValue);

    if (_visual != nullptr)
        _visual->SetContent(nullptr);

    if (_dcomp != nullptr)
        _dcomp->Commit();

    _visual.Reset();
    _target.Reset();
    _dcomp.Reset();
    _swapChain.Reset();

    if (_waitable != nullptr)
        CloseHandle(_waitable);

    _waitable = nullptr;
    _canPresent = false;
    _width = _height = 0;
    _placed = {};
}

bool AsyncPresenter_Dx12::EnsureSwapChain(ID3D12Resource* color, DXGI_COLOR_SPACE_TYPE colorSpace)
{
    const auto desc = color->GetDesc();
    const auto format = SwapChainFormat(desc.Format);

    if (_swapChain != nullptr && desc.Width == _width && desc.Height == _height && format == _format &&
        colorSpace == _colorSpace)
    {
        return true;
    }

    DestroySwapChain();

    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = (UINT) desc.Width;
    sd.Height = desc.Height;
    sd.Format = format;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = BufferCount;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> swapChain1;
    // OptiScaler can be the game's dxgi.dll, the proxy has the system's function
    auto result = DxgiProxy::CreateDxgiFactory2_()(0, __uuidof(IDXGIFactory2), &factory);

    if (SUCCEEDED(result))
        result = factory->CreateSwapChainForComposition(_queue.Get(), &sd, nullptr, &swapChain1);

    if (SUCCEEDED(result))
        result = swapChain1.As(&_swapChain);

    if (SUCCEEDED(result))
        result = DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&_dcomp));

    if (SUCCEEDED(result))
        result = _dcomp->CreateTargetForHwnd(_window, TRUE, &_target);

    if (SUCCEEDED(result))
        result = _dcomp->CreateVisual(&_visual);

    if (SUCCEEDED(result))
        result = _visual->SetContent(_swapChain.Get());

    if (SUCCEEDED(result))
        result = _target->SetRoot(_visual.Get());

    if (SUCCEEDED(result))
        result = _dcomp->Commit();

    if (FAILED(result))
    {
        Fail("Creating the overlay swapchain", result);
        return false;
    }

    _swapChain->SetMaximumFrameLatency(1);
    _waitable = _swapChain->GetFrameLatencyWaitableObject();

    if (colorSpace != DXGI_COLOR_SPACE_CUSTOM)
        _swapChain->SetColorSpace1(colorSpace);

    _width = (UINT) desc.Width;
    _height = desc.Height;
    _format = format;
    _colorSpace = colorSpace;
    return true;
}

// Over the client area of the game's window. Nothing here may send a message to the game's thread, it can be waiting
// for this one to end
void AsyncPresenter_Dx12::Place()
{
    RECT client {};
    POINT origin {};

    if (!GetClientRect(_gameWindow, &client) || !ClientToScreen(_gameWindow, &origin) || client.right <= 0 ||
        client.bottom <= 0)
    {
        return;
    }

    const RECT wanted { origin.x, origin.y, origin.x + client.right, origin.y + client.bottom };

    if (_visible && EqualRect(&wanted, &_placed))
        return;

    // The game may render at another size than its window and let DXGI stretch it
    D2D_MATRIX_3X2_F scale {};
    scale._11 = (float) client.right / _width;
    scale._22 = (float) client.bottom / _height;
    _visual->SetTransform(scale);
    _dcomp->Commit();

    SetWindowPos(_window, HWND_TOPMOST, wanted.left, wanted.top, client.right, client.bottom,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);

    _placed = wanted;
    _visible = true;
}

void AsyncPresenter_Dx12::Hide()
{
    if (_visible)
        ShowWindow(_window, SW_HIDE);

    _visible = false;
    _presentRate = 0.0f;
}

void AsyncPresenter_Dx12::Run()
{
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    WNDCLASSEXW wc {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"OptiScalerAsyncWarp";
    RegisterClassExW(&wc); // fails harmlessly the second time

    // Click-through, never activated, content comes from DirectComposition
    _window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                                  WS_EX_NOREDIRECTIONBITMAP,
                              wc.lpszClassName, L"OptiScaler async warp", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr,
                              wc.hInstance, nullptr);
    _fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (_window == nullptr || _fenceEvent == nullptr)
        Fail("CreateWindow", HRESULT_FROM_WIN32(GetLastError()));
    else
        SetLayeredWindowAttributes(_window, 0, 255, LWA_ALPHA);

    if (!_failed)
        CreateDeviceObjects();

    auto lastNewFrame = steady_clock::time_point {};
    auto rateStart = steady_clock::now();
    uint64_t seenValue = 0;   // newest frame taken
    uint64_t warpedValue = 0; // newest frame the warp has been given
    uint32_t presents = 0;
    uint32_t inFlightIndex = 0;

    while (!_stop && !_failed)
    {
        MSG msg;

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);

        // One present per refresh. A wait that succeeded stays good until the next Present, the swapchain would
        // never signal again otherwise. The timeout keeps the thread able to stop
        if (!_canPresent && _waitable != nullptr)
            _canPresent = WaitForSingleObject(_waitable, 100) == WAIT_OBJECT_0;

        int show = -1;
        uint64_t showValue = 0;
        {
            std::lock_guard lock(_slotMutex);
            const auto done = _gameFence->GetCompletedValue();
            show = _showing;
            showValue = show >= 0 ? _slots[show].gameValue : 0;

            for (int i = 0; i < SlotCount; i++)
            {
                if (_slots[i].gameValue > showValue && _slots[i].gameValue <= done)
                {
                    showValue = _slots[i].gameValue;
                    show = i;
                }
            }

            _showing = show;
        }

        const auto now = steady_clock::now();

        if (showValue > seenValue)
        {
            seenValue = showValue;
            lastNewFrame = now;
        }

        if (show < 0 || now - lastNewFrame > StaleAfter || !GameInFront())
        {
            Hide();
            Sleep(2);
            continue;
        }

        auto& slot = _slots[show];
        auto color = slot.images[Color].Get();

        if (!EnsureSwapChain(color, slot.colorSpace))
            break;

        // Shown before waiting, a hidden window's swapchain may not give its buffers back
        Place();

        if (!_canPresent)
            continue;

        const auto allocator = inFlightIndex++ % InFlight;
        WaitFence(_presentFence.Get(), _allocatorValues[allocator]);

        if (_presentFence->GetCompletedValue() < _allocatorValues[allocator] ||
            FAILED(_allocators[allocator]->Reset()) || FAILED(_list->Reset(_allocators[allocator].Get(), nullptr)))
        {
            Fail("Waiting for the GPU", E_FAIL);
            break;
        }

        Frame frame {};
        frame.slot = show;

        for (int i = 0; i < ImageCount; i++)
            frame.images[i] = slot.used[i] ? slot.images[i].Get() : nullptr;

        auto warped = _warp(_list.Get(), frame, showValue != warpedValue);
        warpedValue = showValue;

        ComPtr<ID3D12Resource> backBuffer;
        auto result = _swapChain->GetBuffer(_swapChain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backBuffer));

        if (FAILED(result))
        {
            _list->Close();
            Fail("GetBuffer", result);
            break;
        }

        Transition(_list.Get(), backBuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);

        if (warped != nullptr)
        {
            _list->CopyResource(backBuffer.Get(), warped);
        }
        else
        {
            Transition(_list.Get(), color, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            _list->CopyResource(backBuffer.Get(), color);
            Transition(_list.Get(), color, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }

        Transition(_list.Get(), backBuffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);

        result = _list->Close();

        if (FAILED(result))
        {
            Fail("Closing the command list", result);
            break;
        }

        const uint64_t value = ++_presentValue;
        {
            std::lock_guard lock(_slotMutex);
            slot.lastRead = value;
        }

        ID3D12CommandList* lists[] = { _list.Get() };
        _queue->ExecuteCommandLists(1, lists);
        result = _swapChain->Present(1, 0);
        _canPresent = false;
        _queue->Signal(_presentFence.Get(), value);
        _allocatorValues[allocator] = value;

        if (FAILED(result))
        {
            Fail("Present", result);
            break;
        }

        presents++;

        if (const duration<float> elapsed = now - rateStart; elapsed.count() >= 0.5f)
        {
            _presentRate = presents / elapsed.count();
            presents = 0;
            rateStart = now;
        }
    }

    Hide();

    if (_presentFence != nullptr)
        DestroySwapChain();

    if (_window != nullptr)
        DestroyWindow(_window);

    if (_fenceEvent != nullptr)
        CloseHandle(_fenceEvent);

    _window = nullptr;
    _fenceEvent = nullptr;
}
