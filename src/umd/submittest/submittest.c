/*
 * submittest - ID3D12CommandQueue::ExecuteCommandLists submits work, it does not wait for it.
 *
 * A renderer hands a frame's command lists to the queue and goes on; it learns that the GPU has finished them
 * from a fence it signals behind them.  Renderers rely on the call being short: one that submits from one thread
 * and checks the fence from another assumes that a submission is either not started or already signalled, and
 * a call that lasts as long as the work keeps it in between for the whole frame.
 *
 * Each round executes one command list that takes the GPU a while (it copies a large texture many times),
 * signals a fence behind it and waits for the fence.  The round measures how long ExecuteCommandLists took and
 * how long it was from the call to the fence being reached.  The call must take a small part of that.  The
 * last copy of every round goes into a readback buffer, whose contents must be the source texture's once the
 * fence is reached: a fence that is reached before the work is done is no better than a call that waits.
 *
 * Two more things hold on a queue that does not wait.  Two queues of one device each reach their own fence
 * after their own work, whichever finishes first.  And a swap chain presents the frames of one queue while
 * another queue is busy: every Present succeeds and the busy queue's work is still done when its fence says so.
 *
 * Usage: submittest
 * Shows a small window while it presents; run it in the interactive session.  Uses only documented Windows APIs, nothing driver specific.
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS /* ID3D12Resource_GetDesc returns a struct */
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROUNDS 12
#define COPIES_PER_ROUND 60
#define WORK_TEXTURE_SIZE 4096
#define GPU_TIMEOUT_MS 20000
#define PAIRED_ROUNDS 6
#define PRESENTED_FRAMES 40
#define FRAMES_PER_BUSY_ROUND 10
#define WINDOW_SIZE 256
/* the call may take this share of the time the work takes, and rounds whose work is over sooner than
 * MEASURABLE_WORK_MS say nothing either way */
#define CALL_SHARE_ALLOWED_PERCENT 25
#define MEASURABLE_WORK_MS 8.0
#define SOURCE_TEXEL 0xff54992bu /* R=2b G=99 B=54 A=ff in DXGI_FORMAT_R8G8B8A8_UNORM memory order */

/* ---- reporting ---- */

static int
report_step(const char *step, HRESULT hr)
{
    printf("[%s] %s 0x%08lx\n", SUCCEEDED(hr) ? "PASS" : "FAIL", step, (unsigned long)hr);
    return SUCCEEDED(hr);
}

static double
now_ms(void)
{
    LARGE_INTEGER frequency, counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return 1000.0 * (double)counter.QuadPart / (double)frequency.QuadPart;
}

/* ---- the queue and its work ---- */

typedef struct {
    const char *name;
    ID3D12Device *device; /* shared by the queues, owned by main */
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    HANDLE fence_reached;
    UINT64 last_signalled;
    ID3D12Resource *upload, *source, *scratch, *readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 footprint_bytes;
} work_queue;

static HRESULT
first_hardware_adapter(IDXGIAdapter1 **adapter)
{
    IDXGIFactory1 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr))
        return hr;
    hr = DXGI_ERROR_NOT_FOUND;
    IDXGIAdapter1 *candidate = NULL;
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(factory, i, &candidate) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 desc;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(candidate, &desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            *adapter = candidate;
            hr = S_OK;
            break;
        }
        IDXGIAdapter1_Release(candidate);
    }
    IDXGIFactory1_Release(factory);
    return hr;
}

static HRESULT
create_texture(ID3D12Device *device, D3D12_RESOURCE_STATES state, ID3D12Resource **texture)
{
    D3D12_HEAP_PROPERTIES heap = { 0 };
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc = { 0 };
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = WORK_TEXTURE_SIZE;
    desc.Height = WORK_TEXTURE_SIZE;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    return ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
                                                &IID_ID3D12Resource, (void **)texture);
}

static HRESULT
create_buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, UINT64 bytes,
              ID3D12Resource **buffer)
{
    D3D12_HEAP_PROPERTIES heap = { 0 };
    heap.Type = type;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc = { 0 };
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
                                                &IID_ID3D12Resource, (void **)buffer);
}

/* execute the open list and signal the fence behind it; *called_at is when ExecuteCommandLists was called and
 * *call_ms the time it took */
static HRESULT
execute_and_signal(work_queue *q, double *called_at, double *call_ms)
{
    HRESULT hr = ID3D12GraphicsCommandList_Close(q->list);
    if (FAILED(hr))
        return hr;
    ID3D12CommandList *const lists[1] = { (ID3D12CommandList *)q->list };
    const double called = now_ms();
    ID3D12CommandQueue_ExecuteCommandLists(q->queue, 1, lists);
    const double returned = now_ms();
    if (called_at)
        *called_at = called;
    if (call_ms)
        *call_ms = returned - called;
    return ID3D12CommandQueue_Signal(q->queue, q->fence, ++q->last_signalled);
}

/* wait for the fence signalled last, then open the list for the next work */
static HRESULT
wait_for_signalled(work_queue *q)
{
    HRESULT hr = ID3D12Fence_SetEventOnCompletion(q->fence, q->last_signalled, q->fence_reached);
    if (SUCCEEDED(hr) && WaitForSingleObject(q->fence_reached, GPU_TIMEOUT_MS) != WAIT_OBJECT_0)
        hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (SUCCEEDED(hr))
        hr = ID3D12CommandAllocator_Reset(q->allocator);
    if (SUCCEEDED(hr))
        hr = ID3D12GraphicsCommandList_Reset(q->list, q->allocator, NULL);
    return hr;
}

/* execute the open list, signal the fence behind it and wait for the fence; *call_ms is the time
 * ExecuteCommandLists took and *work_ms the time from the call until the fence was reached */
static HRESULT
execute_and_wait(work_queue *q, double *call_ms, double *work_ms)
{
    double called = 0.0;
    HRESULT hr = execute_and_signal(q, &called, call_ms);
    if (SUCCEEDED(hr))
        hr = wait_for_signalled(q);
    if (work_ms)
        *work_ms = now_ms() - called;
    return hr;
}

static void
transition(work_queue *q, ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(q->list, 1, &barrier);
}

static int
report_queue_step(const work_queue *q, const char *step, HRESULT hr)
{
    char named[96];
    snprintf(named, sizeof(named), "%s: %s", q->name, step);
    return report_step(named, hr);
}

static int
work_queue_start(work_queue *q, const char *name, ID3D12Device *device)
{
    memset(q, 0, sizeof(*q));
    q->name = name;
    q->device = device;
    D3D12_COMMAND_QUEUE_DESC queue = { 0 };
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    q->fence_reached = CreateEventA(NULL, FALSE, FALSE, NULL);
    int ok = q->fence_reached != NULL &&
             report_queue_step(q, "CreateCommandQueue", ID3D12Device_CreateCommandQueue(q->device, &queue, &IID_ID3D12CommandQueue,
                                                                               (void **)&q->queue)) &&
             report_queue_step(q, "CreateCommandAllocator",
                         ID3D12Device_CreateCommandAllocator(q->device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             &IID_ID3D12CommandAllocator, (void **)&q->allocator)) &&
             report_queue_step(q, "CreateCommandList",
                         ID3D12Device_CreateCommandList(q->device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, q->allocator, NULL,
                                                        &IID_ID3D12GraphicsCommandList, (void **)&q->list)) &&
             report_queue_step(q, "CreateFence", ID3D12Device_CreateFence(q->device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                                 (void **)&q->fence)) &&
             report_queue_step(q, "create the source texture",
                         create_texture(q->device, D3D12_RESOURCE_STATE_COPY_DEST, &q->source)) &&
             report_queue_step(q, "create the scratch texture",
                         create_texture(q->device, D3D12_RESOURCE_STATE_COPY_DEST, &q->scratch));
    if (!ok)
        return 0;
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(q->source);
    ID3D12Device_GetCopyableFootprints(q->device, &desc, 0, 1, 0, &q->footprint, NULL, NULL, &q->footprint_bytes);
    ok = report_queue_step(q, "create the upload buffer", create_buffer(q->device, D3D12_HEAP_TYPE_UPLOAD,
                                                               D3D12_RESOURCE_STATE_GENERIC_READ, q->footprint_bytes,
                                                               &q->upload)) &&
         report_queue_step(q, "create the readback buffer", create_buffer(q->device, D3D12_HEAP_TYPE_READBACK,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, q->footprint_bytes,
                                                                 &q->readback));
    void *bytes = NULL;
    ok = ok && report_queue_step(q, "Map(upload)", ID3D12Resource_Map(q->upload, 0, NULL, &bytes)) && bytes;
    if (!ok)
        return 0;
    for (unsigned y = 0; y < WORK_TEXTURE_SIZE; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)bytes + q->footprint.Offset + (size_t)y * q->footprint.Footprint.RowPitch);
        for (unsigned x = 0; x < WORK_TEXTURE_SIZE; x++)
            row[x] = SOURCE_TEXEL;
    }
    ID3D12Resource_Unmap(q->upload, 0, NULL);
    D3D12_TEXTURE_COPY_LOCATION from = { 0 }, to = { 0 };
    from.pResource = q->upload;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = q->footprint;
    to.pResource = q->source;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    ID3D12GraphicsCommandList_CopyTextureRegion(q->list, &to, 0, 0, 0, &from, NULL);
    transition(q, q->source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return report_queue_step(q, "fill the source texture", execute_and_wait(q, NULL, NULL));
}

static void
work_queue_stop(work_queue *q)
{
    ID3D12Resource *const resources[] = { q->readback, q->upload, q->scratch, q->source };
    for (unsigned i = 0; i < sizeof(resources) / sizeof(resources[0]); i++)
        if (resources[i])
            ID3D12Resource_Release(resources[i]);
    if (q->fence_reached)
        CloseHandle(q->fence_reached);
    if (q->fence)
        ID3D12Fence_Release(q->fence);
    if (q->list)
        ID3D12GraphicsCommandList_Release(q->list);
    if (q->allocator)
        ID3D12CommandAllocator_Release(q->allocator);
    if (q->queue)
        ID3D12CommandQueue_Release(q->queue);
    memset(q, 0, sizeof(*q));
}

/* ---- a round ---- */

typedef struct {
    double call_ms, work_ms;
    unsigned texels_wrong;
} round_result;

static int
compare_ms(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/* record the round's list: wipe the readback buffer's previous contents, keep the GPU busy, then copy the
 * source into the readback buffer */
static void
record_round(work_queue *q)
{
    for (unsigned copy = 0; copy < COPIES_PER_ROUND; copy++)
        ID3D12GraphicsCommandList_CopyResource(q->list, q->scratch, q->source);
    D3D12_TEXTURE_COPY_LOCATION from = { 0 }, to = { 0 };
    from.pResource = q->source;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = q->readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = q->footprint;
    ID3D12GraphicsCommandList_CopyTextureRegion(q->list, &to, 0, 0, 0, &from, NULL);
}

/* count the readback buffer's texels that are not the source's, and wipe it for the next round */
static HRESULT
check_round(work_queue *q, unsigned *texels_wrong)
{
    void *bytes = NULL;
    D3D12_RANGE read = { 0, (SIZE_T)q->footprint_bytes };
    HRESULT hr = ID3D12Resource_Map(q->readback, 0, &read, &bytes);
    if (FAILED(hr))
        return hr;
    *texels_wrong = 0;
    for (unsigned y = 0; y < WORK_TEXTURE_SIZE; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)bytes + q->footprint.Offset + (size_t)y * q->footprint.Footprint.RowPitch);
        for (unsigned x = 0; x < WORK_TEXTURE_SIZE; x++) {
            *texels_wrong += row[x] != SOURCE_TEXEL;
            row[x] = 0; /* the next round has to produce it again */
        }
    }
    D3D12_RANGE written = { 0, (SIZE_T)q->footprint_bytes };
    ID3D12Resource_Unmap(q->readback, 0, &written);
    return S_OK;
}

static HRESULT
run_round(work_queue *q, round_result *result)
{
    record_round(q);
    HRESULT hr = execute_and_wait(q, &result->call_ms, &result->work_ms);
    if (SUCCEEDED(hr))
        hr = check_round(q, &result->texels_wrong);
    return hr;
}

/* ---- one queue: the call is short and the fence follows the work ---- */

static int
call_is_short_and_fence_follows_work(work_queue *q)
{
    double call_ms[ROUNDS], work_ms[ROUNDS];
    unsigned rounds_done = 0, rounds_wrong = 0, texels_wrong = 0;
    HRESULT hr = S_OK;
    for (; rounds_done < ROUNDS && SUCCEEDED(hr); rounds_done++) {
        round_result result = { 0 };
        hr = run_round(q, &result);
        if (FAILED(hr))
            break;
        call_ms[rounds_done] = result.call_ms;
        work_ms[rounds_done] = result.work_ms;
        rounds_wrong += result.texels_wrong != 0;
        texels_wrong += result.texels_wrong;
    }
    char step[112];
    snprintf(step, sizeof(step), "%u of %u rounds of %u copies executed, signalled and waited for", rounds_done,
             ROUNDS, COPIES_PER_ROUND);
    if (!report_step(step, hr))
        return 0;
    if (rounds_wrong)
        printf("[FAIL] the fence was reached before the work was done: after %u rounds the readback buffer had "
               "%u texels that were not the source's\n",
               rounds_wrong, texels_wrong);
    else
        printf("[PASS] after every round the readback buffer held the source texture: the fence was reached "
               "after the work\n");
    qsort(call_ms, rounds_done, sizeof(double), compare_ms);
    qsort(work_ms, rounds_done, sizeof(double), compare_ms);
    const double call = call_ms[rounds_done / 2], work = work_ms[rounds_done / 2];
    const int measurable = work >= MEASURABLE_WORK_MS;
    const int call_is_short = call * 100.0 <= work * CALL_SHARE_ALLOWED_PERCENT;
    if (!measurable)
        printf("[INFO] the work of a round takes %.2f ms (median), too little to tell a call that waits\n", work);
    printf("[%s] ExecuteCommandLists took %.2f ms of the %.2f ms a round's work took (medians, %d%% allowed)\n",
           !measurable ? "INFO" : call_is_short ? "PASS" : "FAIL", call, work, CALL_SHARE_ALLOWED_PERCENT);
    return !rounds_wrong && (!measurable || call_is_short);
}

/* ---- two queues: each fence follows its own queue's work ---- */

static int
each_fence_follows_its_own_work(work_queue *first, work_queue *second)
{
    unsigned rounds_done = 0, rounds_wrong = 0;
    HRESULT hr = S_OK;
    for (; rounds_done < PAIRED_ROUNDS && SUCCEEDED(hr); rounds_done++) {
        /* the queue that is given its work last is waited for first */
        work_queue *const early = rounds_done & 1 ? second : first, *const late = rounds_done & 1 ? first : second;
        unsigned early_wrong = 0, late_wrong = 0;
        record_round(early);
        record_round(late);
        hr = execute_and_signal(early, NULL, NULL);
        if (SUCCEEDED(hr))
            hr = execute_and_signal(late, NULL, NULL);
        if (SUCCEEDED(hr))
            hr = wait_for_signalled(late);
        if (SUCCEEDED(hr))
            hr = check_round(late, &late_wrong);
        if (SUCCEEDED(hr))
            hr = wait_for_signalled(early);
        if (SUCCEEDED(hr))
            hr = check_round(early, &early_wrong);
        if (FAILED(hr))
            break;
        rounds_wrong += early_wrong || late_wrong;
    }
    char step[112];
    snprintf(step, sizeof(step), "%u of %u rounds on two queues at once executed, signalled and waited for",
             rounds_done, PAIRED_ROUNDS);
    if (!report_step(step, hr))
        return 0;
    printf("[%s] two queues: %s\n", rounds_wrong ? "FAIL" : "PASS",
           rounds_wrong ? "a queue's fence was reached before that queue's work was done"
                        : "each queue's fence was reached after its own work");
    return !rounds_wrong;
}

/* ---- presenting from one queue while another is busy ---- */

typedef struct {
    HWND window;
    IDXGISwapChain3 *swap_chain;
    ID3D12DescriptorHeap *target_views;
    ID3D12Resource *back_buffers[2];
    UINT target_view_size;
} presented_window;

static void
presented_window_close(presented_window *w)
{
    for (unsigned i = 0; i < 2; i++)
        if (w->back_buffers[i])
            ID3D12Resource_Release(w->back_buffers[i]);
    if (w->target_views)
        ID3D12DescriptorHeap_Release(w->target_views);
    if (w->swap_chain)
        IDXGISwapChain3_Release(w->swap_chain);
    if (w->window)
        DestroyWindow(w->window);
    memset(w, 0, sizeof(*w));
}

static D3D12_CPU_DESCRIPTOR_HANDLE
target_view(const presented_window *w, UINT back_buffer)
{
    D3D12_CPU_DESCRIPTOR_HANDLE view = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(w->target_views);
    view.ptr += (SIZE_T)back_buffer * w->target_view_size;
    return view;
}

static int
presented_window_open(presented_window *w, work_queue *presenter)
{
    memset(w, 0, sizeof(*w));
    w->window = CreateWindowExA(WS_EX_TOPMOST, "STATIC", "submittest", WS_POPUP | WS_VISIBLE, 40, 40, WINDOW_SIZE,
                                WINDOW_SIZE, NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (!w->window)
        return report_step("create the window", HRESULT_FROM_WIN32(GetLastError()));
    IDXGIFactory2 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory2, (void **)&factory);
    IDXGISwapChain1 *swap_chain = NULL;
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC1 desc = { 0 };
        desc.Width = WINDOW_SIZE;
        desc.Height = WINDOW_SIZE;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)presenter->queue, w->window, &desc, NULL, NULL,
                                                  &swap_chain);
        IDXGIFactory2_Release(factory);
    }
    if (SUCCEEDED(hr)) {
        hr = IDXGISwapChain1_QueryInterface(swap_chain, &IID_IDXGISwapChain3, (void **)&w->swap_chain);
        IDXGISwapChain1_Release(swap_chain);
    }
    if (!report_step("create the swap chain on the presenting queue", hr))
        return 0;
    D3D12_DESCRIPTOR_HEAP_DESC heap = { 0 };
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = 2;
    hr = ID3D12Device_CreateDescriptorHeap(presenter->device, &heap, &IID_ID3D12DescriptorHeap,
                                           (void **)&w->target_views);
    w->target_view_size = ID3D12Device_GetDescriptorHandleIncrementSize(presenter->device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < 2 && SUCCEEDED(hr); i++) {
        hr = IDXGISwapChain3_GetBuffer(w->swap_chain, i, &IID_ID3D12Resource, (void **)&w->back_buffers[i]);
        if (SUCCEEDED(hr))
            ID3D12Device_CreateRenderTargetView(presenter->device, w->back_buffers[i], NULL, target_view(w, i));
    }
    return report_step("create the back buffers' render target views", hr);
}

/* the presenting queue clears and presents frame after frame, waiting for each; the busy queue is given a
 * round's work every few frames and is only waited for when its next round is due */
static int
presents_while_another_queue_is_busy(work_queue *presenter, work_queue *busy)
{
    presented_window w;
    if (!presented_window_open(&w, presenter)) {
        presented_window_close(&w);
        return 0;
    }
    unsigned frames_presented = 0, busy_rounds = 0, busy_rounds_wrong = 0;
    int busy_round_running = 0;
    HRESULT hr = S_OK;
    for (unsigned frame = 0; frame < PRESENTED_FRAMES && SUCCEEDED(hr); frame++) {
        if (frame % FRAMES_PER_BUSY_ROUND == 0) {
            unsigned wrong = 0;
            if (busy_round_running) {
                hr = wait_for_signalled(busy);
                if (SUCCEEDED(hr))
                    hr = check_round(busy, &wrong);
                busy_round_running = 0;
                busy_rounds++;
                busy_rounds_wrong += wrong != 0;
            }
            if (SUCCEEDED(hr)) {
                record_round(busy);
                hr = execute_and_signal(busy, NULL, NULL);
                busy_round_running = SUCCEEDED(hr);
            }
            if (FAILED(hr))
                break;
        }
        const UINT back_buffer = IDXGISwapChain3_GetCurrentBackBufferIndex(w.swap_chain);
        const float colour[4] = { (float)(frame & 1), 0.5f, (float)frame / PRESENTED_FRAMES, 1.0f };
        transition(presenter, w.back_buffers[back_buffer], D3D12_RESOURCE_STATE_PRESENT,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12GraphicsCommandList_ClearRenderTargetView(presenter->list, target_view(&w, back_buffer), colour, 0, NULL);
        transition(presenter, w.back_buffers[back_buffer], D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PRESENT);
        hr = execute_and_signal(presenter, NULL, NULL);
        if (SUCCEEDED(hr))
            hr = IDXGISwapChain3_Present(w.swap_chain, 0, 0);
        if (SUCCEEDED(hr))
            hr = wait_for_signalled(presenter);
        frames_presented += SUCCEEDED(hr);
    }
    if (busy_round_running && SUCCEEDED(hr)) {
        unsigned wrong = 0;
        hr = wait_for_signalled(busy);
        if (SUCCEEDED(hr))
            hr = check_round(busy, &wrong);
        busy_rounds++;
        busy_rounds_wrong += wrong != 0;
    }
    presented_window_close(&w);
    char step[128];
    snprintf(step, sizeof(step), "%u of %u frames presented while the other queue did %u rounds", frames_presented,
             PRESENTED_FRAMES, busy_rounds);
    if (!report_step(step, hr))
        return 0;
    printf("[%s] presenting: %s\n", busy_rounds_wrong ? "FAIL" : "PASS",
           busy_rounds_wrong ? "the busy queue's fence was reached before its work was done"
                             : "the busy queue's fence was reached after its work every time");
    return !busy_rounds_wrong;
}

int
main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    IDXGIAdapter1 *adapter = NULL;
    ID3D12Device *device = NULL;
    work_queue first, second;
    memset(&first, 0, sizeof(first));
    memset(&second, 0, sizeof(second));
    int ok = report_step("find a hardware adapter", first_hardware_adapter(&adapter));
    if (ok) {
        ok = report_step("D3D12CreateDevice", D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0,
                                                                &IID_ID3D12Device, (void **)&device));
        IDXGIAdapter1_Release(adapter);
    }
    ok = ok && work_queue_start(&first, "first queue", device) && work_queue_start(&second, "second queue", device);
    if (ok) {
        ok = call_is_short_and_fence_follows_work(&first);
        ok = each_fence_follows_its_own_work(&first, &second) && ok;
        ok = presents_while_another_queue_is_busy(&first, &second) && ok;
        ok &= report_step("GetDeviceRemovedReason", ID3D12Device_GetDeviceRemovedReason(device));
    }
    work_queue_stop(&second);
    work_queue_stop(&first);
    if (device)
        ID3D12Device_Release(device);
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
