/*
 * sharelifetest - a shared texture lives as long as a handle to it, not as long as its creator's reference.
 *
 * Creator: a D3D11 device creates a 64x64 BGRA8 texture with D3D11_RESOURCE_MISC_SHARED |
 * D3D11_RESOURCE_MISC_SHARED_NTHANDLE, paints it, exports it with IDXGIResource1::CreateSharedHandle and then
 * lets go of it: it releases the texture and its view and flushes.  From then on only the NT handle refers to
 * the texture, which is how a process hands a frame it has finished to whoever opens the handle.
 * Opener: a device that opens the handle afterwards.  The open must succeed and every pixel must still have
 * the creator's colour.
 *
 * Scenarios, each in a process of its own, so that one that takes its process down is reported and the others
 * still run:
 *   second-device   the opener is another D3D11 device in the creator's process (ID3D11Device1::OpenSharedResource1)
 *   d3d12-device    the opener is a D3D12 device in the creator's process (ID3D12Device::OpenSharedHandle)
 *   creator-gone    as second-device, but the creator has released its device as well
 *   other-process   the openers (D3D11, then D3D12) are other processes that inherit the handle
 *   frame-after-frame  a D3D12 device in the creator's process opens the handle again for every frame, on
 *                   several threads, releasing each open once it has the next
 *   texture-stream  the creator hands over one new texture after another and lets go of each while a D3D11
 *                   and a D3D12 device are opening it
 *
 * Usage: sharelifetest [scenario ...]        (default: all of them)
 * SHARELIFETEST_OPENER=<path> runs that executable as the opener process (e.g. the other bitness).
 * Headless; run it in the interactive session.  Uses only documented Windows APIs, nothing driver specific.
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS /* ID3D12Resource_GetDesc returns a struct */
#include <windows.h>
#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEXTURE_WIDTH 64
#define TEXTURE_HEIGHT 64
#define GPU_TIMEOUT_MS 10000
#define PROCESS_TIMEOUT_MS 60000

/* ---- colour ---- */

/* one BGRA8 pixel, in the memory order of DXGI_FORMAT_B8G8R8A8_UNORM */
typedef struct {
    uint8_t b, g, r, a;
} colour;

static const colour CREATOR_COLOUR = { 0x2b, 0x9d, 0x54, 0xff };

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

/* compare a readback of the whole texture with the creator's colour */
static int
report_pixels(const char *who, const uint8_t *first_row, size_t row_pitch)
{
    unsigned differing = 0, first_x = 0, first_y = 0;
    colour first_seen = { 0 };
    for (unsigned y = 0; y < TEXTURE_HEIGHT; y++) {
        for (unsigned x = 0; x < TEXTURE_WIDTH; x++) {
            colour seen;
            memcpy(&seen, first_row + y * row_pitch + x * sizeof(colour), sizeof(colour));
            if (colour_matches(seen, CREATOR_COLOUR))
                continue;
            if (differing++ == 0) {
                first_seen = seen;
                first_x = x;
                first_y = y;
            }
        }
    }
    if (!differing) {
        printf("[PASS] %s: all %d pixels have the creator's colour\n", who, TEXTURE_WIDTH * TEXTURE_HEIGHT);
        return 1;
    }
    printf("[FAIL] %s: expected B=%02x G=%02x R=%02x A=%02x, sees B=%02x G=%02x R=%02x A=%02x at (%u,%u), %u of %d "
           "pixels differ\n",
           who, CREATOR_COLOUR.b, CREATOR_COLOUR.g, CREATOR_COLOUR.r, CREATOR_COLOUR.a, first_seen.b, first_seen.g,
           first_seen.r, first_seen.a, first_x, first_y, differing, TEXTURE_WIDTH * TEXTURE_HEIGHT);
    return 0;
}

/* ---- devices ---- */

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

typedef struct {
    ID3D11Device *device;
    ID3D11DeviceContext *context;
} d3d11_side;

static int
d3d11_side_start(d3d11_side *side, const char *who)
{
    memset(side, 0, sizeof(*side));
    IDXGIAdapter1 *adapter = NULL;
    if (!report_step(who, "find a hardware adapter", first_hardware_adapter(&adapter)))
        return 0;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                   D3D11_SDK_VERSION, &side->device, &level, &side->context);
    IDXGIAdapter1_Release(adapter);
    return report_step(who, "D3D11CreateDevice", hr);
}

static void
d3d11_side_stop(d3d11_side *side)
{
    if (side->context)
        ID3D11DeviceContext_Release(side->context);
    if (side->device)
        ID3D11Device_Release(side->device);
    memset(side, 0, sizeof(*side));
}

/* flush and return once the GPU has finished everything submitted so far */
static HRESULT
d3d11_side_wait_for_gpu(d3d11_side *side)
{
    D3D11_QUERY_DESC desc = { D3D11_QUERY_EVENT, 0 };
    ID3D11Query *done_query = NULL;
    HRESULT hr = ID3D11Device_CreateQuery(side->device, &desc, &done_query);
    if (FAILED(hr))
        return hr;
    ID3D11DeviceContext_End(side->context, (ID3D11Asynchronous *)done_query);
    ID3D11DeviceContext_Flush(side->context);
    DWORD started = GetTickCount();
    for (;;) {
        BOOL done = FALSE;
        hr = ID3D11DeviceContext_GetData(side->context, (ID3D11Asynchronous *)done_query, &done, sizeof(done), 0);
        if (FAILED(hr) || (hr == S_OK && done))
            break;
        if (GetTickCount() - started > GPU_TIMEOUT_MS) {
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
        }
        Sleep(1);
    }
    ID3D11Query_Release(done_query);
    return hr;
}

/* ---- the creator ---- */

/* create and paint the texture, export it, then let go of it: afterwards only *share refers to it */
static int
creator_share_and_let_go(d3d11_side *creator, HANDLE *share)
{
    const char *who = "creator";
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
    ID3D11Texture2D *texture = NULL;
    ID3D11RenderTargetView *target = NULL;
    IDXGIResource1 *resource = NULL;
    *share = NULL;
    int ok = report_step(who, "CreateTexture2D(SHARED | SHARED_NTHANDLE)",
                         ID3D11Device_CreateTexture2D(creator->device, &desc, NULL, &texture)) &&
             report_step(who, "CreateRenderTargetView",
                         ID3D11Device_CreateRenderTargetView(creator->device, (ID3D11Resource *)texture, NULL, &target));
    if (ok) {
        const float rgba[4] = { CREATOR_COLOUR.r / 255.0f, CREATOR_COLOUR.g / 255.0f, CREATOR_COLOUR.b / 255.0f,
                                CREATOR_COLOUR.a / 255.0f };
        ID3D11DeviceContext_ClearRenderTargetView(creator->context, target, rgba);
        ok = report_step(who, "paint, flush and wait for the GPU", d3d11_side_wait_for_gpu(creator)) &&
             report_step(who, "QueryInterface(IDXGIResource1)",
                         ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource1, (void **)&resource));
    }
    if (ok) {
        SECURITY_ATTRIBUTES inheritable = { sizeof(inheritable), NULL, TRUE }; /* opener processes inherit it */
        HRESULT hr = IDXGIResource1_CreateSharedHandle(
            resource, &inheritable, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, share);
        if (SUCCEEDED(hr) && !*share)
            hr = E_HANDLE;
        ok = report_step(who, "CreateSharedHandle", hr);
    }
    if (resource)
        IDXGIResource1_Release(resource);
    if (target)
        ID3D11RenderTargetView_Release(target);
    if (texture)
        ID3D11Texture2D_Release(texture);
    if (!ok)
        return 0;
    /* give the driver every opportunity to destroy what the creator no longer refers to */
    ID3D11DeviceContext_ClearState(creator->context);
    for (int round = 0; round < 3; round++) {
        if (!report_step(who, "let go of the texture: flush and wait for the GPU", d3d11_side_wait_for_gpu(creator)))
            return 0;
        Sleep(50);
    }
    return 1;
}

/* ---- openers ---- */

static int
open_on_d3d11(HANDLE share, const char *who)
{
    d3d11_side opener;
    if (!d3d11_side_start(&opener, who))
        return 0;
    ID3D11Device1 *device1 = NULL;
    ID3D11Texture2D *texture = NULL, *staging = NULL;
    char step[96];
    snprintf(step, sizeof(step), "OpenSharedResource1(%p)", share);
    int ok = report_step(who, "QueryInterface(ID3D11Device1)",
                         ID3D11Device_QueryInterface(opener.device, &IID_ID3D11Device1, (void **)&device1));
    if (ok) {
        HRESULT hr = ID3D11Device1_OpenSharedResource1(device1, share, &IID_ID3D11Texture2D, (void **)&texture);
        if (SUCCEEDED(hr) && !texture)
            hr = E_POINTER;
        ok = report_step(who, step, hr);
    }
    if (ok) {
        D3D11_TEXTURE2D_DESC desc;
        ID3D11Texture2D_GetDesc(texture, &desc);
        ok = desc.Width == TEXTURE_WIDTH && desc.Height == TEXTURE_HEIGHT && desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
        printf("[%s] %s: opened as %ux%u format %u\n", ok ? "PASS" : "FAIL", who, desc.Width, desc.Height,
               (unsigned)desc.Format);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        ok = ok && report_step(who, "CreateTexture2D(staging)",
                               ID3D11Device_CreateTexture2D(opener.device, &desc, NULL, &staging));
    }
    if (ok) {
        ID3D11DeviceContext_CopyResource(opener.context, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
        D3D11_MAPPED_SUBRESOURCE mapped;
        ok = report_step(who, "Map(staging)",
                         ID3D11DeviceContext_Map(opener.context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped));
        if (ok) {
            ok = report_pixels(who, mapped.pData, mapped.RowPitch);
            ID3D11DeviceContext_Unmap(opener.context, (ID3D11Resource *)staging, 0);
        }
    }
    if (opener.device)
        ok &= report_step(who, "GetDeviceRemovedReason", ID3D11Device_GetDeviceRemovedReason(opener.device));
    if (staging)
        ID3D11Texture2D_Release(staging);
    if (texture)
        ID3D11Texture2D_Release(texture);
    if (device1)
        ID3D11Device1_Release(device1);
    d3d11_side_stop(&opener);
    return ok;
}

typedef struct {
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *allocator;
    ID3D12GraphicsCommandList *commands;
    ID3D12Fence *fence;
    HANDLE fence_reached;
    ID3D12Resource *texture;
    ID3D12Resource *readback;
} d3d12_side;

static void
d3d12_side_stop(d3d12_side *side)
{
    if (side->readback)
        ID3D12Resource_Release(side->readback);
    if (side->texture)
        ID3D12Resource_Release(side->texture);
    if (side->fence_reached)
        CloseHandle(side->fence_reached);
    if (side->fence)
        ID3D12Fence_Release(side->fence);
    if (side->commands)
        ID3D12GraphicsCommandList_Release(side->commands);
    if (side->allocator)
        ID3D12CommandAllocator_Release(side->allocator);
    if (side->queue)
        ID3D12CommandQueue_Release(side->queue);
    if (side->device)
        ID3D12Device_Release(side->device);
    memset(side, 0, sizeof(*side));
}

static int
d3d12_side_start(d3d12_side *side, const char *who)
{
    memset(side, 0, sizeof(*side));
    IDXGIAdapter1 *adapter = NULL;
    if (!report_step(who, "find a hardware adapter", first_hardware_adapter(&adapter)))
        return 0;
    HRESULT hr = D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&side->device);
    IDXGIAdapter1_Release(adapter);
    if (!report_step(who, "D3D12CreateDevice", hr))
        return 0;
    D3D12_COMMAND_QUEUE_DESC queue = { 0 };
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    side->fence_reached = CreateEventA(NULL, FALSE, FALSE, NULL);
    return report_step(who, "CreateCommandQueue",
                       ID3D12Device_CreateCommandQueue(side->device, &queue, &IID_ID3D12CommandQueue,
                                                       (void **)&side->queue)) &&
           report_step(who, "CreateCommandAllocator",
                       ID3D12Device_CreateCommandAllocator(side->device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                           &IID_ID3D12CommandAllocator, (void **)&side->allocator)) &&
           report_step(who, "CreateCommandList",
                       ID3D12Device_CreateCommandList(side->device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, side->allocator,
                                                      NULL, &IID_ID3D12GraphicsCommandList, (void **)&side->commands)) &&
           report_step(who, "CreateFence",
                       ID3D12Device_CreateFence(side->device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                (void **)&side->fence)) &&
           side->fence_reached != NULL;
}

static void
d3d12_side_transition(d3d12_side *side, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier = { 0 };
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = side->texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(side->commands, 1, &barrier);
}

static int
open_on_d3d12(HANDLE share, const char *who)
{
    d3d12_side opener;
    int ok = d3d12_side_start(&opener, who);
    char step[96];
    snprintf(step, sizeof(step), "OpenSharedHandle(%p)", share);
    if (ok) {
        HRESULT hr = ID3D12Device_OpenSharedHandle(opener.device, share, &IID_ID3D12Resource, (void **)&opener.texture);
        if (SUCCEEDED(hr) && !opener.texture)
            hr = E_POINTER;
        ok = report_step(who, step, hr);
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = { 0 };
    UINT64 readback_bytes = 0;
    if (ok) {
        D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(opener.texture);
        ok = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width == TEXTURE_WIDTH &&
             desc.Height == TEXTURE_HEIGHT &&
             (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS);
        printf("[%s] %s: opened as %ux%u format %u\n", ok ? "PASS" : "FAIL", who, (unsigned)desc.Width,
               (unsigned)desc.Height, (unsigned)desc.Format);
        ID3D12Device_GetCopyableFootprints(opener.device, &desc, 0, 1, 0, &footprint, NULL, NULL, &readback_bytes);
        D3D12_HEAP_PROPERTIES heap = { 0 };
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC buffer = { 0 };
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = readback_bytes;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = ok && report_step(who, "create the readback buffer",
                               ID3D12Device_CreateCommittedResource(opener.device, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                                    &IID_ID3D12Resource, (void **)&opener.readback));
    }
    if (ok) {
        D3D12_TEXTURE_COPY_LOCATION from = { 0 }, to = { 0 };
        from.pResource = opener.texture;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.pResource = opener.readback;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = footprint;
        /* a texture shared from D3D11 is in the COMMON state and must be returned to it */
        d3d12_side_transition(&opener, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        ID3D12GraphicsCommandList_CopyTextureRegion(opener.commands, &to, 0, 0, 0, &from, NULL);
        d3d12_side_transition(&opener, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        HRESULT hr = ID3D12GraphicsCommandList_Close(opener.commands);
        if (SUCCEEDED(hr)) {
            ID3D12CommandList *const lists[1] = { (ID3D12CommandList *)opener.commands };
            ID3D12CommandQueue_ExecuteCommandLists(opener.queue, 1, lists);
            hr = ID3D12CommandQueue_Signal(opener.queue, opener.fence, 1);
        }
        if (SUCCEEDED(hr))
            hr = ID3D12Fence_SetEventOnCompletion(opener.fence, 1, opener.fence_reached);
        if (SUCCEEDED(hr) && WaitForSingleObject(opener.fence_reached, GPU_TIMEOUT_MS) != WAIT_OBJECT_0)
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        ok = report_step(who, "copy the texture out and wait for the GPU", hr);
    }
    if (ok) {
        void *bytes = NULL;
        D3D12_RANGE read = { 0, (SIZE_T)readback_bytes };
        ok = report_step(who, "Map(readback)", ID3D12Resource_Map(opener.readback, 0, &read, &bytes)) && bytes;
        if (ok) {
            ok = report_pixels(who, (const uint8_t *)bytes + footprint.Offset, footprint.Footprint.RowPitch);
            D3D12_RANGE nothing_written = { 0, 0 };
            ID3D12Resource_Unmap(opener.readback, 0, &nothing_written);
        }
    }
    if (opener.device)
        ok &= report_step(who, "GetDeviceRemovedReason", ID3D12Device_GetDeviceRemovedReason(opener.device));
    d3d12_side_stop(&opener);
    return ok;
}

/* ---- frame after frame ---- */

/* A consumer that is handed the same texture frame after frame opens the handle for every frame and lets the
 * previous open go, from whichever of its threads gets there.  The opens of one device overlap. */
#define FRAME_TAKERS 4
#define FRAMES_PER_TAKER 150

typedef struct {
    ID3D12Device *device;
    HANDLE share;
    HRESULT first_failure;
    unsigned frames_taken;
} frame_taker;

static DWORD WINAPI
frame_taker_main(void *argument)
{
    frame_taker *taker = argument;
    ID3D12Resource *previous_frame = NULL;
    for (unsigned frame = 0; frame < FRAMES_PER_TAKER && SUCCEEDED(taker->first_failure); frame++) {
        ID3D12Resource *this_frame = NULL;
        HRESULT hr = ID3D12Device_OpenSharedHandle(taker->device, taker->share, &IID_ID3D12Resource, (void **)&this_frame);
        if (SUCCEEDED(hr) && !this_frame)
            hr = E_POINTER;
        if (FAILED(hr)) {
            taker->first_failure = hr;
            break;
        }
        taker->frames_taken++;
        if (previous_frame)
            ID3D12Resource_Release(previous_frame);
        previous_frame = this_frame;
    }
    if (previous_frame)
        ID3D12Resource_Release(previous_frame);
    return 0;
}

static int
take_frames_on_d3d12(HANDLE share, const char *who)
{
    d3d12_side consumer;
    int ok = d3d12_side_start(&consumer, who);
    if (ok) {
        frame_taker takers[FRAME_TAKERS];
        HANDLE threads[FRAME_TAKERS];
        unsigned started = 0;
        for (; started < FRAME_TAKERS; started++) {
            takers[started] = (frame_taker){ consumer.device, share, S_OK, 0 };
            threads[started] = CreateThread(NULL, 0, frame_taker_main, &takers[started], 0, NULL);
            if (!threads[started])
                break;
        }
        if (started)
            WaitForMultipleObjects(started, threads, TRUE, INFINITE);
        HRESULT hr = started == FRAME_TAKERS ? S_OK : E_OUTOFMEMORY;
        unsigned frames_taken = 0;
        for (unsigned i = 0; i < started; i++) {
            CloseHandle(threads[i]);
            frames_taken += takers[i].frames_taken;
            if (SUCCEEDED(hr))
                hr = takers[i].first_failure;
        }
        char step[96];
        snprintf(step, sizeof(step), "opened the handle for %u of %u frames on %u threads", frames_taken,
                 FRAME_TAKERS * FRAMES_PER_TAKER, FRAME_TAKERS);
        ok = report_step(who, step, hr);
        /* a frame that was not really opened shows when the device is next used */
        if (ok) {
            hr = ID3D12CommandQueue_Signal(consumer.queue, consumer.fence, 1);
            if (SUCCEEDED(hr))
                hr = ID3D12Fence_SetEventOnCompletion(consumer.fence, 1, consumer.fence_reached);
            if (SUCCEEDED(hr) && WaitForSingleObject(consumer.fence_reached, GPU_TIMEOUT_MS) != WAIT_OBJECT_0)
                hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            ok = report_step(who, "wait for the GPU", hr);
        }
    }
    if (consumer.device)
        ok &= report_step(who, "GetDeviceRemovedReason", ID3D12Device_GetDeviceRemovedReason(consumer.device));
    d3d12_side_stop(&consumer);
    return ok;
}

/* ---- a stream of textures ---- */

/* A creator that keeps handing over new textures (new sizes while a window is being resized, say) lets go of
 * each one as soon as it has handed its handle over, which is while the consumers are opening it. */
#define STREAM_TEXTURES 80
#define STREAM_CONSUMERS 2

typedef struct {
    const char *who;
    ID3D11Device1 *d3d11;       /* this consumer opens on one of the two */
    ID3D12Device *d3d12;
    HANDLE handed_over, opened; /* events: a handle is in .share; this consumer is done with it */
    HANDLE share;               /* NULL: the stream has ended */
    HRESULT first_failure;
    unsigned textures_opened;
} stream_consumer;

static DWORD WINAPI
stream_consumer_main(void *argument)
{
    stream_consumer *consumer = argument;
    for (;;) {
        WaitForSingleObject(consumer->handed_over, INFINITE);
        if (!consumer->share)
            return 0;
        IUnknown *texture = NULL;
        HRESULT hr = consumer->d3d11
                         ? ID3D11Device1_OpenSharedResource1(consumer->d3d11, consumer->share, &IID_ID3D11Texture2D,
                                                             (void **)&texture)
                         : ID3D12Device_OpenSharedHandle(consumer->d3d12, consumer->share, &IID_ID3D12Resource,
                                                         (void **)&texture);
        if (SUCCEEDED(hr) && !texture)
            hr = E_POINTER;
        if (SUCCEEDED(hr))
            consumer->textures_opened++;
        else if (SUCCEEDED(consumer->first_failure))
            consumer->first_failure = hr;
        if (texture)
            IUnknown_Release(texture);
        SetEvent(consumer->opened);
    }
}

/* create one texture of the stream and its handle; the caller lets go of the texture */
static HRESULT
creator_stream_texture(d3d11_side *creator, unsigned index, ID3D11Texture2D **texture, HANDLE *share)
{
    D3D11_TEXTURE2D_DESC desc = { 0 };
    desc.Width = 256 + 8 * index;
    desc.Height = 144 + 4 * index;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    IDXGIResource1 *resource = NULL;
    *texture = NULL;
    *share = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(creator->device, &desc, NULL, texture);
    if (SUCCEEDED(hr))
        hr = ID3D11Texture2D_QueryInterface(*texture, &IID_IDXGIResource1, (void **)&resource);
    if (SUCCEEDED(hr))
        hr = IDXGIResource1_CreateSharedHandle(resource, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                               NULL, share);
    if (SUCCEEDED(hr) && !*share)
        hr = E_HANDLE;
    if (resource)
        IDXGIResource1_Release(resource);
    if (FAILED(hr) && *texture) {
        ID3D11Texture2D_Release(*texture);
        *texture = NULL;
    }
    return hr;
}

static int
stream_textures(d3d11_side *creator)
{
    d3d11_side d3d11_opener;
    d3d12_side d3d12_opener;
    stream_consumer consumers[STREAM_CONSUMERS] = { { "D3D11 consumer (stream)" }, { "D3D12 consumer (stream)" } };
    HANDLE threads[STREAM_CONSUMERS] = { NULL, NULL };
    int ok = d3d11_side_start(&d3d11_opener, consumers[0].who);
    ok &= d3d12_side_start(&d3d12_opener, consumers[1].who);
    ok = ok && report_step(consumers[0].who, "QueryInterface(ID3D11Device1)",
                           ID3D11Device_QueryInterface(d3d11_opener.device, &IID_ID3D11Device1,
                                                       (void **)&consumers[0].d3d11));
    consumers[1].d3d12 = d3d12_opener.device;
    for (unsigned i = 0; ok && i < STREAM_CONSUMERS; i++) {
        consumers[i].handed_over = CreateEventA(NULL, FALSE, FALSE, NULL);
        consumers[i].opened = CreateEventA(NULL, FALSE, FALSE, NULL);
        threads[i] = CreateThread(NULL, 0, stream_consumer_main, &consumers[i], 0, NULL);
        ok = consumers[i].handed_over && consumers[i].opened && threads[i];
    }
    HRESULT creator_failure = S_OK;
    for (unsigned index = 0; ok && index < STREAM_TEXTURES && SUCCEEDED(creator_failure); index++) {
        ID3D11Texture2D *texture = NULL;
        HANDLE share = NULL;
        creator_failure = creator_stream_texture(creator, index, &texture, &share);
        if (FAILED(creator_failure))
            break;
        for (unsigned i = 0; i < STREAM_CONSUMERS; i++) {
            consumers[i].share = share;
            SetEvent(consumers[i].handed_over);
        }
        /* let go at a different moment of the consumers' opens for every texture */
        for (volatile unsigned spin = 0; spin < index * 4000u; spin++)
            ;
        ID3D11Texture2D_Release(texture);
        ID3D11DeviceContext_Flush(creator->context);
        for (unsigned i = 0; i < STREAM_CONSUMERS; i++)
            WaitForSingleObject(consumers[i].opened, INFINITE);
        CloseHandle(share);
    }
    ok = ok && report_step("creator", "create the stream's textures and their handles", creator_failure);
    for (unsigned i = 0; i < STREAM_CONSUMERS; i++) {
        if (threads[i]) {
            consumers[i].share = NULL;
            SetEvent(consumers[i].handed_over);
            WaitForSingleObject(threads[i], INFINITE);
            CloseHandle(threads[i]);
            char step[112];
            snprintf(step, sizeof(step), "opened %u of %u textures while their creator let go of them",
                     consumers[i].textures_opened, STREAM_TEXTURES);
            HRESULT hr = consumers[i].first_failure;
            if (SUCCEEDED(hr) && consumers[i].textures_opened != STREAM_TEXTURES)
                hr = E_FAIL;
            ok &= report_step(consumers[i].who, step, hr);
        }
        if (consumers[i].handed_over)
            CloseHandle(consumers[i].handed_over);
        if (consumers[i].opened)
            CloseHandle(consumers[i].opened);
    }
    if (d3d11_opener.device)
        ok &= report_step(consumers[0].who, "GetDeviceRemovedReason",
                          ID3D11Device_GetDeviceRemovedReason(d3d11_opener.device));
    if (d3d12_opener.device)
        ok &= report_step(consumers[1].who, "GetDeviceRemovedReason",
                          ID3D12Device_GetDeviceRemovedReason(d3d12_opener.device));
    if (consumers[0].d3d11)
        ID3D11Device1_Release(consumers[0].d3d11);
    d3d12_side_stop(&d3d12_opener);
    d3d11_side_stop(&d3d11_opener);
    return ok;
}

/* ---- processes ---- */

/* run "<executable> <arguments>" with this process's inheritable handles and report how it ended */
static int
run_process(const char *executable, const char *arguments, const char *what)
{
    char command[MAX_PATH + 128];
    snprintf(command, sizeof(command), "\"%s\" %s", executable, arguments);
    STARTUPINFOA startup;
    memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started;
    if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &started)) { /* inherits stdout */
        printf("[FAIL] %s: CreateProcess(%s) failed %lu\n", what, executable, (unsigned long)GetLastError());
        return 0;
    }
    CloseHandle(started.hThread);
    DWORD code = 99;
    if (WaitForSingleObject(started.hProcess, PROCESS_TIMEOUT_MS) != WAIT_OBJECT_0) {
        printf("[FAIL] %s: its process did not finish within %d s\n", what, PROCESS_TIMEOUT_MS / 1000);
        TerminateProcess(started.hProcess, 99);
        CloseHandle(started.hProcess);
        return 0;
    }
    GetExitCodeProcess(started.hProcess, &code);
    CloseHandle(started.hProcess);
    if (code > 1) /* 0 and 1 are the process's own verdict; anything else is how it died */
        printf("[FAIL] %s: its process died with exit code 0x%08lx\n", what, (unsigned long)code);
    return code == 0;
}

/* the opener process: "sharelifetest opener <d3d11|d3d12> <handle>" */
static int
opener_process_main(const char *api, const char *handle)
{
    HANDLE share = (HANDLE)(uintptr_t)strtoull(handle, NULL, 0);
    int ok = !strcmp(api, "d3d12") ? open_on_d3d12(share, "D3D12 opener (other process)")
                                   : open_on_d3d11(share, "D3D11 opener (other process)");
    return ok ? 0 : 1;
}

static int
open_in_other_process(HANDLE share, const char *api)
{
    char executable[MAX_PATH], arguments[64], what[64];
    /* SHARELIFETEST_OPENER=<exe>: open from another build (32-bit <-> 64-bit) */
    DWORD named = GetEnvironmentVariableA("SHARELIFETEST_OPENER", executable, MAX_PATH);
    if (named == 0 || named >= MAX_PATH)
        GetModuleFileNameA(NULL, executable, MAX_PATH);
    snprintf(arguments, sizeof(arguments), "opener %s 0x%llx", api, (unsigned long long)(uintptr_t)share);
    snprintf(what, sizeof(what), "%s opener (other process)", api);
    return run_process(executable, arguments, what);
}

/* ---- scenarios ---- */

static const char *const SCENARIOS[] = { "second-device", "d3d12-device", "creator-gone", "other-process",
                                         "frame-after-frame", "texture-stream" };
#define SCENARIO_COUNT (sizeof(SCENARIOS) / sizeof(SCENARIOS[0]))

static int
is_scenario(const char *name)
{
    for (unsigned i = 0; i < SCENARIO_COUNT; i++)
        if (!strcmp(name, SCENARIOS[i]))
            return 1;
    return 0;
}

/* the scenario process: "sharelifetest scenario <name>" */
static int
scenario_process_main(const char *scenario)
{
    d3d11_side creator;
    HANDLE share = NULL;
    int ok = d3d11_side_start(&creator, "creator") && creator_share_and_let_go(&creator, &share);
    if (ok && !strcmp(scenario, "second-device")) {
        ok = open_on_d3d11(share, "D3D11 opener (second device)");
    } else if (ok && !strcmp(scenario, "d3d12-device")) {
        ok = open_on_d3d12(share, "D3D12 opener (same process)");
    } else if (ok && !strcmp(scenario, "creator-gone")) {
        d3d11_side_stop(&creator);
        printf("[PASS] creator: released its device\n");
        ok = open_on_d3d11(share, "D3D11 opener (creator gone)");
    } else if (ok && !strcmp(scenario, "texture-stream")) {
        ok = stream_textures(&creator);
    } else if (ok && !strcmp(scenario, "frame-after-frame")) {
        ok = take_frames_on_d3d12(share, "D3D12 consumer (frame after frame)");
        ok = ok && open_on_d3d12(share, "D3D12 opener (after the frames)");
    } else if (ok) {
        ok = open_in_other_process(share, "d3d11");
        ok &= open_in_other_process(share, "d3d12");
    }
    if (creator.device)
        ok &= report_step("creator", "GetDeviceRemovedReason", ID3D11Device_GetDeviceRemovedReason(creator.device));
    if (share)
        CloseHandle(share);
    d3d11_side_stop(&creator);
    return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); /* a crash ends the process, no dialog */
    if (argc == 4 && !strcmp(argv[1], "opener"))
        return opener_process_main(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "scenario") && is_scenario(argv[2]))
        return scenario_process_main(argv[2]);
    for (int i = 1; i < argc; i++) {
        if (!is_scenario(argv[i])) {
            printf("usage: sharelifetest [second-device] [d3d12-device] [creator-gone] [other-process]\n");
            return 2;
        }
    }

    char executable[MAX_PATH];
    GetModuleFileNameA(NULL, executable, MAX_PATH);
    int all_ok = 1;
    for (unsigned i = 0; i < SCENARIO_COUNT; i++) {
        int chosen = argc == 1;
        for (int a = 1; a < argc; a++)
            chosen |= !strcmp(argv[a], SCENARIOS[i]);
        if (!chosen)
            continue;
        char arguments[64];
        snprintf(arguments, sizeof(arguments), "scenario %s", SCENARIOS[i]);
        printf("-- %s\n", SCENARIOS[i]);
        int ok = run_process(executable, arguments, SCENARIOS[i]);
        printf("[%s] %s: the texture outlives its creator's reference\n", ok ? "PASS" : "FAIL", SCENARIOS[i]);
        all_ok &= ok;
    }
    printf("RESULT: %s\n", all_ok ? "PASS" : "FAIL");
    return all_ok ? 0 : 1;
}
