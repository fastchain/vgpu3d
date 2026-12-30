/*
 * share12test - a texture produced on a D3D11 device, shared by NT handle and consumed on a D3D12 device.
 *
 * Producer: a D3D11 device with a small pool of 64x64 BGRA8 textures created with
 * D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE and exported with
 * IDXGIResource1::CreateSharedHandle.  Every frame it repaints the next pool slot with that frame's
 * colour, flushes and waits for the GPU (EVENT query).
 * Consumer: a D3D12 device on the same adapter.  It opens every pool slot once with
 * ID3D12Device::OpenSharedHandle, and every frame copies the repainted slot to a readback buffer and
 * compares all of its pixels with the frame's colour, so stale or late content is caught too.
 *
 * Two phases, so a failure can be pinned to the process boundary or not:
 *   same-process   both devices in this process, the consumer opens the producer's own handles
 *   cross-process  the consumer is a second process and gets the handles through DuplicateHandle
 *
 * Usage: share12test [same|cross] [frames]        (default: both phases, 120 frames each)
 * SHARE12TEST_CONSUMER=<path> runs that executable as the consumer process (e.g. the other bitness).
 * Headless; run it in the interactive session.  Uses only documented Windows APIs, nothing driver specific.
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS /* ID3D12Resource_GetDesc returns a struct */
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEXTURE_WIDTH 64
#define TEXTURE_HEIGHT 64
#define POOL_SIZE 3
#define DEFAULT_FRAMES 120
#define GPU_TIMEOUT_MS 10000
#define PEER_TIMEOUT_MS 60000
#define MAX_REPORTED_FRAMES 8

/* ---- colour ---- */

/* one BGRA8 pixel, in the memory order of DXGI_FORMAT_B8G8R8A8_UNORM */
typedef struct {
    uint8_t b, g, r, a;
} colour;

/* every frame has its own colour; frames that reuse a pool slot (POOL_SIZE apart) differ in every channel */
static colour
colour_of_frame(uint32_t frame)
{
    colour c;
    c.b = (uint8_t)(frame * 83 + 3);
    c.g = (uint8_t)(frame * 59 + 101);
    c.r = (uint8_t)(frame * 37 + 11);
    c.a = 0xff;
    return c;
}

static int
colour_matches(colour seen, colour expected)
{
    return abs(seen.b - expected.b) <= 1 && abs(seen.g - expected.g) <= 1 && abs(seen.r - expected.r) <= 1 &&
           seen.a == expected.a;
}

/* ---- reporting ---- */

static int
report_step(const char *who, const char *step, HRESULT hr)
{
    printf("[%s] %s: %s 0x%08lx\n", SUCCEEDED(hr) ? "PASS" : "FAIL", who, step, (unsigned long)hr);
    return SUCCEEDED(hr);
}

static int
report_removed_reason(const char *who, const char *api, HRESULT reason)
{
    printf("[%s] %s: %s GetDeviceRemovedReason 0x%08lx%s\n", reason == S_OK ? "PASS" : "FAIL", who, api,
           (unsigned long)reason, reason == S_OK ? "" : " (device removed)");
    return reason == S_OK;
}

/* ---- adapter ---- */

static HRESULT
first_hardware_adapter(IDXGIAdapter1 **adapter, LUID *luid)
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
            printf("adapter: %ls (vendor %04x device %04x)\n", desc.Description, desc.VendorId, desc.DeviceId);
            *adapter = candidate;
            *luid = desc.AdapterLuid;
            hr = S_OK;
            break;
        }
        IDXGIAdapter1_Release(candidate);
    }
    IDXGIFactory1_Release(factory);
    return hr;
}

static HRESULT
adapter_by_luid(LUID luid, IDXGIAdapter1 **adapter)
{
    IDXGIFactory1 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory);
    if (FAILED(hr))
        return hr;
    hr = DXGI_ERROR_NOT_FOUND;
    IDXGIAdapter1 *candidate = NULL;
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(factory, i, &candidate) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 desc;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(candidate, &desc)) && desc.AdapterLuid.LowPart == luid.LowPart &&
            desc.AdapterLuid.HighPart == luid.HighPart) {
            *adapter = candidate;
            hr = S_OK;
            break;
        }
        IDXGIAdapter1_Release(candidate);
    }
    IDXGIFactory1_Release(factory);
    return hr;
}

/* ---- producer: the D3D11 side ---- */

typedef struct {
    LUID adapter;
    ID3D11Device *device;
    ID3D11DeviceContext *context;
    ID3D11Query *gpu_done;
    ID3D11Texture2D *texture[POOL_SIZE];
    ID3D11RenderTargetView *target[POOL_SIZE];
    HANDLE share[POOL_SIZE];     /* NT handles from CreateSharedHandle, owned by the producer */
    colour painted[POOL_SIZE];   /* what each slot holds now */
    colour previous[POOL_SIZE];  /* what it held before its last repaint */
    int repainted[POOL_SIZE];
} producer;

static void
producer_stop(producer *p)
{
    for (unsigned slot = 0; slot < POOL_SIZE; slot++) {
        if (p->share[slot])
            CloseHandle(p->share[slot]);
        if (p->target[slot])
            ID3D11RenderTargetView_Release(p->target[slot]);
        if (p->texture[slot])
            ID3D11Texture2D_Release(p->texture[slot]);
    }
    if (p->gpu_done)
        ID3D11Query_Release(p->gpu_done);
    if (p->context)
        ID3D11DeviceContext_Release(p->context);
    if (p->device)
        ID3D11Device_Release(p->device);
    memset(p, 0, sizeof(*p));
}

static int
producer_start(producer *p)
{
    memset(p, 0, sizeof(*p));
    IDXGIAdapter1 *adapter = NULL;
    if (!report_step("producer", "find a hardware adapter", first_hardware_adapter(&adapter, &p->adapter)))
        return 0;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &p->device, &level, &p->context);
    IDXGIAdapter1_Release(adapter);
    if (!report_step("producer", "D3D11CreateDevice", hr))
        return 0;
    D3D11_QUERY_DESC query = { D3D11_QUERY_EVENT, 0 };
    if (!report_step("producer", "CreateQuery(EVENT)", ID3D11Device_CreateQuery(p->device, &query, &p->gpu_done)))
        return 0;

    D3D11_TEXTURE2D_DESC desc = { 0 };
    desc.Width = TEXTURE_WIDTH;
    desc.Height = TEXTURE_HEIGHT;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (unsigned slot = 0; slot < POOL_SIZE; slot++) {
        char step[96];
        snprintf(step, sizeof(step), "slot %u CreateTexture2D(SHARED | SHARED_NTHANDLE)", slot);
        if (!report_step("producer", step, ID3D11Device_CreateTexture2D(p->device, &desc, NULL, &p->texture[slot])))
            return 0;
        snprintf(step, sizeof(step), "slot %u CreateRenderTargetView", slot);
        if (!report_step("producer", step,
                         ID3D11Device_CreateRenderTargetView(p->device, (ID3D11Resource *)p->texture[slot], NULL,
                                                             &p->target[slot])))
            return 0;
        IDXGIResource1 *resource = NULL;
        snprintf(step, sizeof(step), "slot %u QueryInterface(IDXGIResource1)", slot);
        if (!report_step("producer", step,
                         ID3D11Texture2D_QueryInterface(p->texture[slot], &IID_IDXGIResource1, (void **)&resource)))
            return 0;
        hr = IDXGIResource1_CreateSharedHandle(resource, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                               NULL, &p->share[slot]);
        IDXGIResource1_Release(resource);
        if (SUCCEEDED(hr) && !p->share[slot])
            hr = E_HANDLE;
        snprintf(step, sizeof(step), "slot %u CreateSharedHandle", slot);
        if (!report_step("producer", step, hr))
            return 0;
    }
    return 1;
}

/* repaint one slot and return once the GPU has finished it, so another device may read it */
static HRESULT
producer_paint(producer *p, unsigned slot, colour c)
{
    const float rgba[4] = { c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f };
    ID3D11DeviceContext_ClearRenderTargetView(p->context, p->target[slot], rgba);
    ID3D11DeviceContext_End(p->context, (ID3D11Asynchronous *)p->gpu_done);
    ID3D11DeviceContext_Flush(p->context);
    DWORD started = GetTickCount();
    for (;;) {
        BOOL done = FALSE;
        HRESULT hr = ID3D11DeviceContext_GetData(p->context, (ID3D11Asynchronous *)p->gpu_done, &done, sizeof(done), 0);
        if (FAILED(hr))
            return hr;
        if (hr == S_OK && done)
            break;
        if (GetTickCount() - started > GPU_TIMEOUT_MS)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(1);
    }
    p->previous[slot] = p->painted[slot];
    p->repainted[slot] = p->painted[slot].a != 0;
    p->painted[slot] = c;
    return S_OK;
}

/* the producer's own view of a slot (pixel 0,0), to tell "never painted" from "not seen by the consumer" */
static HRESULT
producer_read_back(producer *p, unsigned slot, colour *seen)
{
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(p->texture[slot], &desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    ID3D11Texture2D *staging = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(p->device, &desc, NULL, &staging);
    if (FAILED(hr))
        return hr;
    ID3D11DeviceContext_CopyResource(p->context, (ID3D11Resource *)staging, (ID3D11Resource *)p->texture[slot]);
    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = ID3D11DeviceContext_Map(p->context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr)) {
        memcpy(seen, mapped.pData, sizeof(*seen));
        ID3D11DeviceContext_Unmap(p->context, (ID3D11Resource *)staging, 0);
    }
    ID3D11Texture2D_Release(staging);
    return hr;
}

/* ---- consumer: the D3D12 side ---- */

enum frame_outcome { FRAME_MATCHES = 1, FRAME_DIFFERS = 2, FRAME_NOT_READ = 3 };

/* what the consumer found in one frame; fixed layout, it crosses the process (and bitness) boundary */
typedef struct {
    uint32_t outcome;          /* enum frame_outcome */
    colour seen;               /* first differing pixel, or pixel (0,0) when the frame matches */
    uint32_t differing_pixels; /* of TEXTURE_WIDTH * TEXTURE_HEIGHT */
    uint32_t first_x, first_y;
} frame_verdict;

typedef struct {
    const char *who;
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *commands;
    ID3D12Fence *fence;
    HANDLE fence_reached;
    UINT64 fence_value;
    ID3D12Resource *texture[POOL_SIZE]; /* the producer's pool, opened on this device */
    ID3D12Resource *readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 readback_bytes;
} consumer;

static int
consumer_report_removed_reason(consumer *c)
{
    return report_removed_reason(c->who, "D3D12", ID3D12Device_GetDeviceRemovedReason(c->device));
}

static void
consumer_stop(consumer *c)
{
    for (unsigned slot = 0; slot < POOL_SIZE; slot++)
        if (c->texture[slot])
            ID3D12Resource_Release(c->texture[slot]);
    if (c->readback)
        ID3D12Resource_Release(c->readback);
    if (c->fence_reached)
        CloseHandle(c->fence_reached);
    if (c->fence)
        ID3D12Fence_Release(c->fence);
    if (c->commands)
        ID3D12GraphicsCommandList_Release(c->commands);
    if (c->allocator)
        ID3D12CommandAllocator_Release(c->allocator);
    if (c->queue)
        ID3D12CommandQueue_Release(c->queue);
    if (c->device)
        ID3D12Device_Release(c->device);
    memset(c, 0, sizeof(*c));
}

static int
consumer_start(consumer *c, const char *who, LUID producer_adapter)
{
    memset(c, 0, sizeof(*c));
    c->who = who;
    IDXGIAdapter1 *adapter = NULL;
    if (!report_step(who, "find the producer's adapter", adapter_by_luid(producer_adapter, &adapter)))
        return 0;
    HRESULT hr = D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&c->device);
    IDXGIAdapter1_Release(adapter);
    if (!report_step(who, "D3D12CreateDevice", hr))
        return 0;
    D3D12_COMMAND_QUEUE_DESC queue = { 0 };
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!report_step(who, "CreateCommandQueue",
                     ID3D12Device_CreateCommandQueue(c->device, &queue, &IID_ID3D12CommandQueue, (void **)&c->queue)))
        return 0;
    if (!report_step(who, "CreateCommandAllocator",
                     ID3D12Device_CreateCommandAllocator(c->device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         &IID_ID3D12CommandAllocator, (void **)&c->allocator)))
        return 0;
    hr = ID3D12Device_CreateCommandList(c->device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, c->allocator, NULL,
                                        &IID_ID3D12GraphicsCommandList, (void **)&c->commands);
    if (SUCCEEDED(hr))
        hr = ID3D12GraphicsCommandList_Close(c->commands); /* created recording; every frame resets it */
    if (!report_step(who, "CreateCommandList", hr))
        return 0;
    if (!report_step(who, "CreateFence",
                     ID3D12Device_CreateFence(c->device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&c->fence)))
        return 0;
    c->fence_reached = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!c->fence_reached)
        return report_step(who, "CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
    return 1;
}

/* the readback buffer every frame is copied into; sized from the first opened texture */
static HRESULT
consumer_create_readback(consumer *c, const D3D12_RESOURCE_DESC *texture)
{
    ID3D12Device_GetCopyableFootprints(c->device, texture, 0, 1, 0, &c->footprint, NULL, NULL, &c->readback_bytes);
    D3D12_HEAP_PROPERTIES heap = { 0 };
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer = { 0 };
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = c->readback_bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return ID3D12Device_CreateCommittedResource(c->device, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                (void **)&c->readback);
}

/* open the producer's whole pool; share[] are handles valid in this process */
static int
consumer_open_pool(consumer *c, const HANDLE share[POOL_SIZE])
{
    for (unsigned slot = 0; slot < POOL_SIZE; slot++) {
        char step[96];
        snprintf(step, sizeof(step), "slot %u OpenSharedHandle(%p)", slot, share[slot]);
        HRESULT hr = ID3D12Device_OpenSharedHandle(c->device, share[slot], &IID_ID3D12Resource, (void **)&c->texture[slot]);
        if (SUCCEEDED(hr) && !c->texture[slot])
            hr = E_POINTER;
        if (!report_step(c->who, step, hr)) {
            consumer_report_removed_reason(c);
            return 0;
        }
        D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(c->texture[slot]);
        int same_shape = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == TEXTURE_WIDTH &&
                         desc.Height == TEXTURE_HEIGHT && desc.DepthOrArraySize == 1 &&
                         (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS);
        printf("[%s] %s: slot %u opened as %ux%u format %u\n", same_shape ? "PASS" : "FAIL", c->who, slot,
               (unsigned)desc.Width, (unsigned)desc.Height, (unsigned)desc.Format);
        if (!same_shape)
            return 0;
        if (!c->readback && !report_step(c->who, "create the readback buffer", consumer_create_readback(c, &desc))) {
            consumer_report_removed_reason(c);
            return 0;
        }
    }
    return 1;
}

static void
consumer_transition(consumer *c, ID3D12Resource *texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(c->commands, 1, &barrier);
}

/* copy one slot into the readback buffer and wait for the GPU; names the failing step */
static HRESULT
consumer_copy_out(consumer *c, unsigned slot, const char **failed_step)
{
    HRESULT hr;
    *failed_step = "CommandAllocator::Reset";
    if (FAILED(hr = ID3D12CommandAllocator_Reset(c->allocator)))
        return hr;
    *failed_step = "CommandList::Reset";
    if (FAILED(hr = ID3D12GraphicsCommandList_Reset(c->commands, c->allocator, NULL)))
        return hr;
    D3D12_TEXTURE_COPY_LOCATION from = { 0 }, to = { 0 };
    from.pResource = c->texture[slot];
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    to.pResource = c->readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = c->footprint;
    /* a texture shared from D3D11 is in the COMMON state and must be returned to it */
    consumer_transition(c, c->texture[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyTextureRegion(c->commands, &to, 0, 0, 0, &from, NULL);
    consumer_transition(c, c->texture[slot], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    *failed_step = "CommandList::Close";
    if (FAILED(hr = ID3D12GraphicsCommandList_Close(c->commands)))
        return hr;
    ID3D12CommandList *const lists[1] = { (ID3D12CommandList *)c->commands };
    ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
    *failed_step = "CommandQueue::Signal";
    if (FAILED(hr = ID3D12CommandQueue_Signal(c->queue, c->fence, ++c->fence_value)))
        return hr;
    *failed_step = "Fence::SetEventOnCompletion";
    if (FAILED(hr = ID3D12Fence_SetEventOnCompletion(c->fence, c->fence_value, c->fence_reached)))
        return hr;
    *failed_step = "wait for the GPU copy";
    if (WaitForSingleObject(c->fence_reached, GPU_TIMEOUT_MS) != WAIT_OBJECT_0)
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    *failed_step = "GetDeviceRemovedReason after the copy";
    return ID3D12Device_GetDeviceRemovedReason(c->device);
}

/* read one slot back and compare every pixel with the frame's colour */
static frame_verdict
consumer_check_frame(consumer *c, uint32_t frame, unsigned slot, colour expected)
{
    frame_verdict verdict = { 0 };
    verdict.outcome = FRAME_NOT_READ;
    char step[128];
    const char *failed_step = "";
    HRESULT hr = consumer_copy_out(c, slot, &failed_step);
    void *bytes = NULL;
    if (SUCCEEDED(hr)) {
        failed_step = "Map(readback)";
        D3D12_RANGE read = { 0, (SIZE_T)c->readback_bytes };
        hr = ID3D12Resource_Map(c->readback, 0, &read, &bytes);
    }
    if (FAILED(hr) || !bytes) {
        snprintf(step, sizeof(step), "frame %u slot %u %s", (unsigned)frame, slot, failed_step);
        report_step(c->who, step, FAILED(hr) ? hr : E_POINTER);
        consumer_report_removed_reason(c);
        return verdict;
    }
    verdict.outcome = FRAME_MATCHES;
    memcpy(&verdict.seen, (const uint8_t *)bytes + c->footprint.Offset, sizeof(colour));
    for (uint32_t y = 0; y < TEXTURE_HEIGHT; y++) {
        const uint8_t *row = (const uint8_t *)bytes + c->footprint.Offset + (size_t)y * c->footprint.Footprint.RowPitch;
        for (uint32_t x = 0; x < TEXTURE_WIDTH; x++) {
            colour seen;
            memcpy(&seen, row + x * sizeof(colour), sizeof(colour));
            if (colour_matches(seen, expected))
                continue;
            if (verdict.differing_pixels++ == 0) {
                verdict.outcome = FRAME_DIFFERS;
                verdict.seen = seen;
                verdict.first_x = x;
                verdict.first_y = y;
            }
        }
    }
    D3D12_RANGE nothing_written = { 0, 0 };
    ID3D12Resource_Unmap(c->readback, 0, &nothing_written);
    return verdict;
}

/* ---- the exchange between the producer process and a consumer process ---- */

enum consumer_request { REQUEST_OPEN_POOL = 1, REQUEST_CHECK_FRAME = 2, REQUEST_FINISH = 3 };

/* shared memory; 64-bit fields first so 32- and 64-bit builds agree on the layout */
typedef struct {
    uint64_t share[POOL_SIZE]; /* the pool's handles, duplicated into the consumer process */
    uint32_t adapter_low, adapter_high;
    uint32_t request;          /* enum consumer_request */
    uint32_t frame;
    uint32_t slot;
    colour expected;
    uint32_t pool_opened;      /* reply to REQUEST_OPEN_POOL */
    frame_verdict verdict;     /* reply to REQUEST_CHECK_FRAME */
} exchange;
_Static_assert(sizeof(colour) == 4, "colour is one BGRA8 pixel");
_Static_assert(sizeof(frame_verdict) == 20, "frame_verdict layout");
_Static_assert(sizeof(exchange) == POOL_SIZE * 8 + 48, "exchange layout must not depend on the bitness");

enum { CONSUMER_OK = 0, CONSUMER_BAD_ARGUMENTS = 2, CONSUMER_NO_DEVICE = 3, CONSUMER_PRODUCER_DIED = 4,
       CONSUMER_SAW_FAILURES = 5 };

/* the consumer process: "share12test consumer <mapping> <request event> <reply event> <producer pid>" */
static int
consumer_process_main(char **argv)
{
    const char *who = "consumer (other process)";
    HANDLE mapping = (HANDLE)(uintptr_t)strtoull(argv[2], NULL, 0);
    HANDLE request_ready = (HANDLE)(uintptr_t)strtoull(argv[3], NULL, 0);
    HANDLE reply_ready = (HANDLE)(uintptr_t)strtoull(argv[4], NULL, 0);
    HANDLE producer_process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(argv[5], NULL, 0));
    exchange *shared = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(exchange));
    if (!shared || !producer_process) {
        report_step(who, "attach to the producer process", HRESULT_FROM_WIN32(GetLastError()));
        return CONSUMER_BAD_ARGUMENTS;
    }
    consumer c;
    LUID adapter;
    adapter.LowPart = shared->adapter_low;
    adapter.HighPart = (LONG)shared->adapter_high;
    if (!consumer_start(&c, who, adapter))
        return CONSUMER_NO_DEVICE;

    int failures = 0;
    for (;;) {
        HANDLE either[2] = { request_ready, producer_process };
        DWORD woke = WaitForMultipleObjects(2, either, FALSE, INFINITE);
        if (woke != WAIT_OBJECT_0) {
            printf("[FAIL] %s: the producer process died\n", who);
            consumer_report_removed_reason(&c);
            return CONSUMER_PRODUCER_DIED;
        }
        if (shared->request == REQUEST_OPEN_POOL) {
            HANDLE share[POOL_SIZE];
            for (unsigned slot = 0; slot < POOL_SIZE; slot++)
                share[slot] = (HANDLE)(uintptr_t)shared->share[slot];
            shared->pool_opened = (uint32_t)consumer_open_pool(&c, share);
            failures += !shared->pool_opened;
            for (unsigned slot = 0; slot < POOL_SIZE; slot++)
                CloseHandle(share[slot]); /* the opened resources keep the textures alive */
        } else if (shared->request == REQUEST_CHECK_FRAME) {
            shared->verdict = consumer_check_frame(&c, shared->frame, shared->slot, shared->expected);
            failures += shared->verdict.outcome != FRAME_MATCHES;
        } else {
            failures += !consumer_report_removed_reason(&c);
            consumer_stop(&c);
            SetEvent(reply_ready);
            return failures ? CONSUMER_SAW_FAILURES : CONSUMER_OK;
        }
        SetEvent(reply_ready);
    }
}

typedef struct {
    HANDLE process;
    HANDLE mapping;
    exchange *shared;
    HANDLE request_ready;
    HANDLE reply_ready;
} consumer_process;

static void
consumer_process_close(consumer_process *other)
{
    if (other->shared)
        UnmapViewOfFile(other->shared);
    if (other->mapping)
        CloseHandle(other->mapping);
    if (other->request_ready)
        CloseHandle(other->request_ready);
    if (other->reply_ready)
        CloseHandle(other->reply_ready);
    if (other->process)
        CloseHandle(other->process);
    memset(other, 0, sizeof(*other));
}

static int
consumer_process_launch(consumer_process *other, LUID producer_adapter)
{
    memset(other, 0, sizeof(*other));
    SECURITY_ATTRIBUTES inheritable = { sizeof(inheritable), NULL, TRUE };
    other->mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, &inheritable, PAGE_READWRITE, 0, sizeof(exchange), NULL);
    other->request_ready = CreateEventA(&inheritable, FALSE, FALSE, NULL);
    other->reply_ready = CreateEventA(&inheritable, FALSE, FALSE, NULL);
    if (other->mapping)
        other->shared = MapViewOfFile(other->mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(exchange));
    if (!other->shared || !other->request_ready || !other->reply_ready)
        return report_step("producer", "create the exchange with the consumer process", HRESULT_FROM_WIN32(GetLastError()));
    memset(other->shared, 0, sizeof(exchange));
    other->shared->adapter_low = producer_adapter.LowPart;
    other->shared->adapter_high = (uint32_t)producer_adapter.HighPart;

    char executable[MAX_PATH], command[MAX_PATH + 128];
    /* SHARE12TEST_CONSUMER=<exe>: consume from another build (32-bit <-> 64-bit) */
    DWORD named = GetEnvironmentVariableA("SHARE12TEST_CONSUMER", executable, MAX_PATH);
    if (named == 0 || named >= MAX_PATH)
        GetModuleFileNameA(NULL, executable, MAX_PATH);
    snprintf(command, sizeof(command), "\"%s\" consumer 0x%llx 0x%llx 0x%llx %lu", executable,
             (unsigned long long)(uintptr_t)other->mapping, (unsigned long long)(uintptr_t)other->request_ready,
             (unsigned long long)(uintptr_t)other->reply_ready, (unsigned long)GetCurrentProcessId());
    STARTUPINFOA startup;
    memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started;
    if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &started)) /* inherits stdout */
        return report_step("producer", "CreateProcess(consumer)", HRESULT_FROM_WIN32(GetLastError()));
    CloseHandle(started.hThread);
    other->process = started.hProcess;
    printf("[PASS] producer: started the consumer process %lu (%s)\n", (unsigned long)started.dwProcessId, executable);
    return 1;
}

/* send one request and wait for its reply; reports the consumer process dying or going silent */
static int
consumer_process_ask(consumer_process *other, enum consumer_request request, const char *doing)
{
    other->shared->request = request;
    SetEvent(other->request_ready);
    HANDLE either[2] = { other->reply_ready, other->process };
    DWORD woke = WaitForMultipleObjects(2, either, FALSE, PEER_TIMEOUT_MS);
    if (woke == WAIT_OBJECT_0)
        return 1;
    if (woke == WAIT_OBJECT_0 + 1) {
        DWORD code = 0;
        GetExitCodeProcess(other->process, &code);
        printf("[FAIL] producer: the consumer process died (exit code 0x%08lx) while %s\n", (unsigned long)code, doing);
    } else {
        printf("[FAIL] producer: the consumer process did not answer within %d s while %s\n", PEER_TIMEOUT_MS / 1000,
               doing);
        TerminateProcess(other->process, 99);
    }
    return 0;
}

/* give the consumer process its own handles to the pool */
static int
consumer_process_receive_pool(consumer_process *other, const producer *p)
{
    for (unsigned slot = 0; slot < POOL_SIZE; slot++) {
        HANDLE theirs = NULL;
        if (!DuplicateHandle(GetCurrentProcess(), p->share[slot], other->process, &theirs, 0, FALSE,
                             DUPLICATE_SAME_ACCESS)) {
            char step[64];
            snprintf(step, sizeof(step), "slot %u DuplicateHandle to the consumer process", slot);
            return report_step("producer", step, HRESULT_FROM_WIN32(GetLastError()));
        }
        other->shared->share[slot] = (uint64_t)(uintptr_t)theirs;
    }
    printf("[PASS] producer: duplicated %d handles into the consumer process\n", POOL_SIZE);
    return consumer_process_ask(other, REQUEST_OPEN_POOL, "opening the pool") && other->shared->pool_opened;
}

static int
consumer_process_finish(consumer_process *other)
{
    if (!consumer_process_ask(other, REQUEST_FINISH, "finishing"))
        return 0;
    DWORD code = 99;
    if (WaitForSingleObject(other->process, GPU_TIMEOUT_MS) != WAIT_OBJECT_0) {
        printf("[FAIL] producer: the consumer process did not exit\n");
        TerminateProcess(other->process, 99);
        return 0;
    }
    GetExitCodeProcess(other->process, &code);
    printf("[%s] producer: the consumer process exited with %lu\n", code == CONSUMER_OK ? "PASS" : "FAIL",
           (unsigned long)code);
    return code == CONSUMER_OK;
}

/* ---- a sharing phase: one producer, one consumer, many frames ---- */

/* the consumer of a phase: in this process, or another process behind the exchange */
typedef struct {
    const char *phase;
    consumer *same_process;
    consumer_process *other_process;
} consumer_side;

/* 0 when the consumer could not be asked at all (its process died or went silent) */
static int
consumer_side_check_frame(consumer_side *side, uint32_t frame, unsigned slot, colour expected, frame_verdict *verdict)
{
    if (side->same_process) {
        *verdict = consumer_check_frame(side->same_process, frame, slot, expected);
        return 1;
    }
    char doing[64];
    snprintf(doing, sizeof(doing), "checking frame %u (slot %u)", (unsigned)frame, slot);
    side->other_process->shared->frame = frame;
    side->other_process->shared->slot = slot;
    side->other_process->shared->expected = expected;
    if (!consumer_process_ask(side->other_process, REQUEST_CHECK_FRAME, doing))
        return 0;
    *verdict = side->other_process->shared->verdict;
    return 1;
}

static void
report_differing_frame(producer *p, const char *phase, uint32_t frame, unsigned slot, colour expected,
                       const frame_verdict *verdict)
{
    const char *looks_like = "";
    if (p->repainted[slot] && colour_matches(verdict->seen, p->previous[slot]))
        looks_like = " - STALE: the slot's previous frame";
    else if (!(verdict->seen.b | verdict->seen.g | verdict->seen.r | verdict->seen.a))
        looks_like = " - empty: nothing the producer painted";
    printf("[FAIL] %s frame %u slot %u: expected B=%02x G=%02x R=%02x A=%02x, consumer sees B=%02x G=%02x R=%02x "
           "A=%02x at (%u,%u), %u of %u pixels differ%s\n",
           phase, (unsigned)frame, slot, expected.b, expected.g, expected.r, expected.a, verdict->seen.b,
           verdict->seen.g, verdict->seen.r, verdict->seen.a, (unsigned)verdict->first_x, (unsigned)verdict->first_y,
           (unsigned)verdict->differing_pixels, TEXTURE_WIDTH * TEXTURE_HEIGHT, looks_like);
    colour own = { 0 };
    HRESULT hr = producer_read_back(p, slot, &own);
    if (FAILED(hr))
        printf("       producer's own D3D11 readback of slot %u failed 0x%08lx\n", slot, (unsigned long)hr);
    else
        printf("       producer's own D3D11 readback of slot %u: B=%02x G=%02x R=%02x A=%02x (%s)\n", slot, own.b,
               own.g, own.r, own.a, colour_matches(own, expected) ? "correct on D3D11" : "wrong on D3D11 too");
}

/* repaint and check the pool for many frames; 1 when every frame matched */
static int
share_frames(producer *p, consumer_side *side, uint32_t frames)
{
    uint32_t matched = 0, differing = 0, frame;
    for (frame = 0; frame < frames; frame++) {
        unsigned slot = frame % POOL_SIZE;
        colour expected = colour_of_frame(frame);
        char step[64];
        HRESULT hr = producer_paint(p, slot, expected);
        if (FAILED(hr)) {
            snprintf(step, sizeof(step), "frame %u slot %u paint, flush and wait for the GPU", (unsigned)frame, slot);
            report_step("producer", step, hr);
            break;
        }
        frame_verdict verdict;
        if (!consumer_side_check_frame(side, frame, slot, expected, &verdict))
            break;
        if (verdict.outcome == FRAME_MATCHES) {
            matched++;
            continue;
        }
        if (verdict.outcome != FRAME_DIFFERS)
            break; /* the consumer reported the failing step itself */
        if (++differing <= MAX_REPORTED_FRAMES)
            report_differing_frame(p, side->phase, frame, slot, expected, &verdict);
    }
    int all_matched = matched == frames;
    printf("[%s] %s: %u of %u frames matched%s\n", all_matched ? "PASS" : "FAIL", side->phase, (unsigned)matched,
           (unsigned)frames, frame < frames ? " (stopped early)" : "");
    return all_matched;
}

static int
share_in_same_process(uint32_t frames)
{
    printf("-- same-process: D3D11 producer and D3D12 consumer in one process\n");
    producer p;
    consumer c = { 0 };
    int ok = producer_start(&p);
    int consumer_started = ok && consumer_start(&c, "consumer (same process)", p.adapter);
    ok = consumer_started && consumer_open_pool(&c, p.share);
    if (ok) {
        consumer_side side = { "same-process", &c, NULL };
        ok = share_frames(&p, &side, frames);
    }
    if (p.device)
        ok &= report_removed_reason("producer", "D3D11", ID3D11Device_GetDeviceRemovedReason(p.device));
    if (c.device)
        ok &= consumer_report_removed_reason(&c);
    consumer_stop(&c);
    producer_stop(&p);
    return ok;
}

static int
share_across_processes(uint32_t frames)
{
    printf("-- cross-process: D3D11 producer here, D3D12 consumer in another process\n");
    producer p;
    consumer_process other = { 0 };
    int ok = producer_start(&p);
    int launched = ok && consumer_process_launch(&other, p.adapter);
    ok = launched && consumer_process_receive_pool(&other, &p);
    if (ok) {
        consumer_side side = { "cross-process", NULL, &other };
        ok = share_frames(&p, &side, frames);
    }
    if (p.device)
        ok &= report_removed_reason("producer", "D3D11", ID3D11Device_GetDeviceRemovedReason(p.device));
    /* the consumer process reports its own D3D12 removed reason when it finishes or fails */
    if (launched && WaitForSingleObject(other.process, 0) == WAIT_TIMEOUT)
        ok &= consumer_process_finish(&other);
    else
        ok = 0;
    consumer_process_close(&other);
    producer_stop(&p);
    return ok;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); /* a crash ends the process, no dialog */
    if (argc == 6 && !strcmp(argv[1], "consumer"))
        return consumer_process_main(argv);

    int same = 1, cross = 1;
    uint32_t frames = DEFAULT_FRAMES;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "same"))
            cross = 0;
        else if (!strcmp(argv[i], "cross"))
            same = 0;
        else if (strtoul(argv[i], NULL, 0) > 0)
            frames = (uint32_t)strtoul(argv[i], NULL, 0);
        else {
            printf("usage: share12test [same|cross] [frames]\n");
            return 2;
        }
    }
    int same_ok = !same || share_in_same_process(frames);
    int cross_ok = !cross || share_across_processes(frames);
    if (same)
        printf("[%s] same-process D3D11 -> D3D12 sharing\n", same_ok ? "PASS" : "FAIL");
    if (cross)
        printf("[%s] cross-process D3D11 -> D3D12 sharing\n", cross_ok ? "PASS" : "FAIL");
    printf("RESULT: %s\n", same_ok && cross_ok ? "PASS" : "FAIL");
    return same_ok && cross_ok ? 0 : 1;
}
