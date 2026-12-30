/*
 * resizetest - resizing a swap chain gives its old back buffers' memory back.
 *
 * A window that is being resized has its swap chain resized with it, many times a second.  Every
 * ResizeBuffers replaces the back buffers, and the memory of the buffers it replaces has to come back:
 * a driver that keeps it until the process exits uses up the machine's memory within a minute of a
 * user dragging a window edge, and then every process on the desktop fails, the compositor first.
 *
 * Each swap chain here is drawn to, presented and resized RESIZES times between a few sizes.  The memory
 * the machine has committed and the address space the process uses are read after a warm-up and again at
 * the end, once the last replaced buffers have had a moment to be released.  Neither may grow by more than
 * a few sets of back buffers.  Every round presents a frame: Windows itself keeps back buffers that were
 * never presented until their swap chain is destroyed, on any driver.
 *
 * The same is asked of a D3D12 flip swap chain, a D3D11 flip swap chain and a D3D11 blt swap chain.
 *
 * Usage: resizetest
 * Shows a window while it runs; run it in the interactive session.  Uses only documented Windows APIs, nothing driver specific.
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define WARM_UP_RESIZES 12
#define RESIZES 120
#define WIDEST 1600
#define TALLEST 900
#define SIZES 8
#define BACK_BUFFERS 3
#define GPU_TIMEOUT_MS 20000
/* one set of back buffers at the widest size; memory may grow by this many sets and no more */
#define BACK_BUFFER_SET_BYTES ((uint64_t)WIDEST * TALLEST * 4 * BACK_BUFFERS)
#define SETS_ALLOWED 6
#define RELEASE_WAIT_MS 10000
#define RELEASE_POLL_MS 200

/* ---- reporting ---- */

static int
report_step(const char *step, HRESULT hr)
{
    printf("[%s] %s 0x%08lx\n", SUCCEEDED(hr) ? "PASS" : "FAIL", step, (unsigned long)hr);
    return SUCCEEDED(hr);
}

/* ---- memory in use ---- */

typedef struct memory_in_use {
    uint64_t machine_committed;
    uint64_t process_address_space;
} memory_in_use;

static memory_in_use
memory_in_use_now(void)
{
    memory_in_use m = { 0, 0 };
    PERFORMANCE_INFORMATION machine;
    if (GetPerformanceInfo(&machine, sizeof(machine)))
        m.machine_committed = (uint64_t)machine.CommitTotal * machine.PageSize;
    MEMORYSTATUSEX process;
    process.dwLength = sizeof(process);
    if (GlobalMemoryStatusEx(&process))
        m.process_address_space = process.ullTotalVirtual - process.ullAvailVirtual;
    return m;
}

static void pump_messages(void);

/* Old back buffers are given back a little after the resize that replaced them, so the memory is read
 * once it has stopped falling, or after RELEASE_WAIT_MS at the latest. */
static memory_in_use
memory_in_use_once_old_buffers_are_released(memory_in_use before)
{
    const int64_t allowed = (int64_t)(BACK_BUFFER_SET_BYTES * SETS_ALLOWED);
    memory_in_use m = memory_in_use_now();
    for (unsigned waited = 0; waited < RELEASE_WAIT_MS; waited += RELEASE_POLL_MS) {
        if ((int64_t)(m.machine_committed - before.machine_committed) <= allowed &&
            (int64_t)(m.process_address_space - before.process_address_space) <= allowed)
            break;
        Sleep(RELEASE_POLL_MS);
        pump_messages();
        m = memory_in_use_now();
    }
    return m;
}

static int
report_memory_kept(const char *swap_chain_kind, memory_in_use before, memory_in_use after)
{
    const int64_t committed = (int64_t)(after.machine_committed - before.machine_committed);
    const int64_t address_space = (int64_t)(after.process_address_space - before.process_address_space);
    const int64_t allowed = (int64_t)(BACK_BUFFER_SET_BYTES * SETS_ALLOWED);
    const int kept = committed > allowed || address_space > allowed;
    printf("[%s] %s: %d resizes grew committed memory by %lld MB and the process's address space by %lld MB "
           "(allowed %lld MB, one set of back buffers is %llu MB)\n",
           kept ? "FAIL" : "PASS", swap_chain_kind, RESIZES, (long long)(committed / (1 << 20)),
           (long long)(address_space / (1 << 20)), (long long)(allowed / (1 << 20)),
           (unsigned long long)(BACK_BUFFER_SET_BYTES >> 20));
    return !kept;
}

/* ---- the resized window ---- */

typedef struct window_size {
    UINT width, height;
} window_size;

/* the sizes a dragged window edge goes through, there and back */
static window_size
size_after(unsigned resizes)
{
    unsigned step = resizes % (2 * SIZES);
    if (step >= SIZES)
        step = 2 * SIZES - step;
    const window_size s = { WIDEST - 40 * step, TALLEST - 24 * step };
    return s;
}

static HWND
open_window(const char *title)
{
    return CreateWindowExA(WS_EX_TOPMOST, "STATIC", title, WS_POPUP | WS_VISIBLE, 20, 20, WIDEST, TALLEST, NULL, NULL,
                           GetModuleHandleA(NULL), NULL);
}

static void
pump_messages(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
        DispatchMessageA(&msg);
}

static HRESULT
first_hardware_adapter(IDXGIFactory2 *factory, IDXGIAdapter1 **adapter)
{
    for (UINT i = 0; IDXGIFactory2_EnumAdapters1(factory, i, adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 desc;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(*adapter, &desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            return S_OK;
        IDXGIAdapter1_Release(*adapter);
        *adapter = NULL;
    }
    return DXGI_ERROR_NOT_FOUND;
}

static DXGI_SWAP_CHAIN_DESC1
swap_chain_desc(DXGI_SWAP_EFFECT swap_effect)
{
    DXGI_SWAP_CHAIN_DESC1 desc = { 0 };
    desc.Width = WIDEST;
    desc.Height = TALLEST;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = swap_effect == DXGI_SWAP_EFFECT_DISCARD ? 1 : BACK_BUFFERS;
    desc.SwapEffect = swap_effect;
    return desc;
}

/* ---- a D3D12 swap chain ---- */

typedef struct d3d12_presenter {
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE fence_reached;
    UINT64 fence_value;
    ID3D12DescriptorHeap *target_views;
    IDXGISwapChain3 *swap_chain;
} d3d12_presenter;

static HRESULT
d3d12_wait_for_gpu(d3d12_presenter *p)
{
    HRESULT hr = ID3D12CommandQueue_Signal(p->queue, p->fence, ++p->fence_value);
    if (SUCCEEDED(hr))
        hr = ID3D12Fence_SetEventOnCompletion(p->fence, p->fence_value, p->fence_reached);
    if (SUCCEEDED(hr) && WaitForSingleObject(p->fence_reached, GPU_TIMEOUT_MS) != WAIT_OBJECT_0)
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    return hr;
}

/* clear the current back buffer, present it, and wait until the GPU no longer uses it */
static HRESULT
d3d12_present_a_frame(d3d12_presenter *p, unsigned frame)
{
    ID3D12Resource *back_buffer = NULL;
    HRESULT hr = IDXGISwapChain3_GetBuffer(p->swap_chain, IDXGISwapChain3_GetCurrentBackBufferIndex(p->swap_chain),
                                           &IID_ID3D12Resource, (void **)&back_buffer);
    if (FAILED(hr))
        return hr;
    const D3D12_CPU_DESCRIPTOR_HANDLE view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(p->target_views);
    ID3D12Device_CreateRenderTargetView(p->device, back_buffer, NULL, view);
    hr = ID3D12CommandAllocator_Reset(p->allocator);
    if (SUCCEEDED(hr))
        hr = ID3D12GraphicsCommandList_Reset(p->list, p->allocator, NULL);
    if (SUCCEEDED(hr)) {
        const float colour[4] = { (float)(frame & 1), 0.4f, (float)(frame % 16) / 16.0f, 1.0f };
        D3D12_RESOURCE_BARRIER barrier = { 0 };
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = back_buffer;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12GraphicsCommandList_ResourceBarrier(p->list, 1, &barrier);
        ID3D12GraphicsCommandList_ClearRenderTargetView(p->list, view, colour, 0, NULL);
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        ID3D12GraphicsCommandList_ResourceBarrier(p->list, 1, &barrier);
        hr = ID3D12GraphicsCommandList_Close(p->list);
    }
    if (SUCCEEDED(hr)) {
        ID3D12CommandList *lists[1] = { (ID3D12CommandList *)p->list };
        ID3D12CommandQueue_ExecuteCommandLists(p->queue, 1, lists);
        hr = IDXGISwapChain3_Present(p->swap_chain, 0, 0);
    }
    if (SUCCEEDED(hr))
        hr = d3d12_wait_for_gpu(p);
    ID3D12Resource_Release(back_buffer);
    return hr;
}

static void
d3d12_presenter_close(d3d12_presenter *p)
{
    if (p->swap_chain)
        IDXGISwapChain3_Release(p->swap_chain);
    if (p->target_views)
        ID3D12DescriptorHeap_Release(p->target_views);
    if (p->fence_reached)
        CloseHandle(p->fence_reached);
    if (p->fence)
        ID3D12Fence_Release(p->fence);
    if (p->list)
        ID3D12GraphicsCommandList_Release(p->list);
    if (p->allocator)
        ID3D12CommandAllocator_Release(p->allocator);
    if (p->queue)
        ID3D12CommandQueue_Release(p->queue);
    if (p->device)
        ID3D12Device_Release(p->device);
    memset(p, 0, sizeof(*p));
}

static int
d3d12_presenter_open(d3d12_presenter *p, IDXGIFactory2 *factory, IDXGIAdapter1 *adapter, HWND window)
{
    memset(p, 0, sizeof(*p));
    if (!report_step("D3D12CreateDevice", D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0,
                                                            &IID_ID3D12Device, (void **)&p->device)))
        return 0;
    D3D12_COMMAND_QUEUE_DESC queue = { 0 };
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    HRESULT hr = ID3D12Device_CreateCommandQueue(p->device, &queue, &IID_ID3D12CommandQueue, (void **)&p->queue);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateCommandAllocator(p->device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 &IID_ID3D12CommandAllocator, (void **)&p->allocator);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateCommandList(p->device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, p->allocator, NULL,
                                            &IID_ID3D12GraphicsCommandList, (void **)&p->list);
    if (SUCCEEDED(hr))
        hr = ID3D12GraphicsCommandList_Close(p->list);
    if (SUCCEEDED(hr))
        hr = ID3D12Device_CreateFence(p->device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&p->fence);
    if (SUCCEEDED(hr)) {
        p->fence_reached = CreateEventA(NULL, FALSE, FALSE, NULL);
        D3D12_DESCRIPTOR_HEAP_DESC heap = { 0 };
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.NumDescriptors = 1;
        hr = ID3D12Device_CreateDescriptorHeap(p->device, &heap, &IID_ID3D12DescriptorHeap, (void **)&p->target_views);
    }
    if (!report_step("D3D12: create the queue, command list and fence", hr))
        return 0;
    IDXGISwapChain1 *swap_chain = NULL;
    const DXGI_SWAP_CHAIN_DESC1 desc = swap_chain_desc(DXGI_SWAP_EFFECT_FLIP_DISCARD);
    hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)p->queue, window, &desc, NULL, NULL, &swap_chain);
    if (SUCCEEDED(hr)) {
        hr = IDXGISwapChain1_QueryInterface(swap_chain, &IID_IDXGISwapChain3, (void **)&p->swap_chain);
        IDXGISwapChain1_Release(swap_chain);
    }
    return report_step("D3D12: create the flip swap chain", hr);
}

static int
d3d12_swap_chain_gives_memory_back(IDXGIFactory2 *factory, IDXGIAdapter1 *adapter)
{
    const HWND window = open_window("resizetest D3D12");
    d3d12_presenter p;
    int ok = d3d12_presenter_open(&p, factory, adapter, window);
    memory_in_use before = { 0, 0 };
    HRESULT hr = S_OK;
    unsigned resizes = 0;
    for (; ok && resizes < WARM_UP_RESIZES + RESIZES && SUCCEEDED(hr); resizes++) {
        if (resizes == WARM_UP_RESIZES)
            before = memory_in_use_now();
        hr = d3d12_present_a_frame(&p, resizes);
        if (SUCCEEDED(hr)) {
            const window_size s = size_after(resizes + 1);
            SetWindowPos(window, NULL, 0, 0, s.width, s.height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            pump_messages();
            hr = IDXGISwapChain3_ResizeBuffers(p.swap_chain, 0, s.width, s.height, DXGI_FORMAT_UNKNOWN, 0);
        }
    }
    if (ok) {
        char step[96];
        snprintf(step, sizeof(step), "D3D12: %u frames presented and swap chain resizes done", resizes);
        ok = report_step(step, hr);
    }
    if (ok)
        ok = report_step("D3D12: GetDeviceRemovedReason", ID3D12Device_GetDeviceRemovedReason(p.device));
    if (ok)
        ok = report_memory_kept("D3D12 flip swap chain", before, memory_in_use_once_old_buffers_are_released(before));
    d3d12_presenter_close(&p);
    DestroyWindow(window);
    return ok;
}

/* ---- a D3D11 swap chain ---- */

static int
d3d11_swap_chain_gives_memory_back(IDXGIFactory2 *factory, IDXGIAdapter1 *adapter, DXGI_SWAP_EFFECT swap_effect,
                                   const char *swap_chain_kind)
{
    const HWND window = open_window("resizetest D3D11");
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGISwapChain1 *swap_chain = NULL;
    char step[128];
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &device, NULL, &context);
    if (SUCCEEDED(hr)) {
        const DXGI_SWAP_CHAIN_DESC1 desc = swap_chain_desc(swap_effect);
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)device, window, &desc, NULL, NULL, &swap_chain);
    }
    snprintf(step, sizeof(step), "%s: create the device and the swap chain", swap_chain_kind);
    int ok = report_step(step, hr);
    memory_in_use before = { 0, 0 };
    unsigned resizes = 0;
    for (; ok && resizes < WARM_UP_RESIZES + RESIZES && SUCCEEDED(hr); resizes++) {
        if (resizes == WARM_UP_RESIZES)
            before = memory_in_use_now();
        ID3D11Texture2D *back_buffer = NULL;
        ID3D11RenderTargetView *view = NULL;
        hr = IDXGISwapChain1_GetBuffer(swap_chain, 0, &IID_ID3D11Texture2D, (void **)&back_buffer);
        if (SUCCEEDED(hr))
            hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)back_buffer, NULL, &view);
        if (SUCCEEDED(hr)) {
            const float colour[4] = { 0.4f, (float)(resizes & 1), (float)(resizes % 16) / 16.0f, 1.0f };
            ID3D11DeviceContext_ClearRenderTargetView(context, view, colour);
            hr = IDXGISwapChain1_Present(swap_chain, 0, 0);
        }
        if (view)
            ID3D11RenderTargetView_Release(view);
        if (back_buffer)
            ID3D11Texture2D_Release(back_buffer);
        if (SUCCEEDED(hr)) {
            const window_size s = size_after(resizes + 1);
            SetWindowPos(window, NULL, 0, 0, s.width, s.height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            pump_messages();
            ID3D11DeviceContext_ClearState(context);
            ID3D11DeviceContext_Flush(context);
            hr = IDXGISwapChain1_ResizeBuffers(swap_chain, 0, s.width, s.height, DXGI_FORMAT_UNKNOWN, 0);
        }
    }
    if (ok) {
        snprintf(step, sizeof(step), "%s: %u frames presented and swap chain resizes done", swap_chain_kind, resizes);
        ok = report_step(step, hr);
    }
    if (ok) {
        snprintf(step, sizeof(step), "%s: GetDeviceRemovedReason", swap_chain_kind);
        ok = report_step(step, ID3D11Device_GetDeviceRemovedReason(device));
    }
    if (ok)
        ok = report_memory_kept(swap_chain_kind, before, memory_in_use_once_old_buffers_are_released(before));
    if (swap_chain)
        IDXGISwapChain1_Release(swap_chain);
    if (context)
        ID3D11DeviceContext_Release(context);
    if (device)
        ID3D11Device_Release(device);
    DestroyWindow(window);
    return ok;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    IDXGIFactory2 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    int ok = report_step("CreateDXGIFactory1", CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory));
    ok = ok && report_step("find a hardware adapter", first_hardware_adapter(factory, &adapter));
    if (ok) {
        ok = d3d12_swap_chain_gives_memory_back(factory, adapter);
        ok = d3d11_swap_chain_gives_memory_back(factory, adapter, DXGI_SWAP_EFFECT_FLIP_DISCARD,
                                                "D3D11 flip swap chain") && ok;
        ok = d3d11_swap_chain_gives_memory_back(factory, adapter, DXGI_SWAP_EFFECT_DISCARD, "D3D11 blt swap chain") && ok;
    }
    if (adapter)
        IDXGIAdapter1_Release(adapter);
    if (factory)
        IDXGIFactory2_Release(factory);
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
