/*
 * sharebusytest - a shared texture can be opened while another process creates and releases textures.
 *
 * A compositor opens the surfaces applications show it, at any moment, while those applications create
 * and release surfaces of their own (a window being resized replaces its back buffers many times a
 * second).  An open must not fail because some other process created or released a texture at the same
 * moment: a compositor that is refused a surface gives up, and the desktop goes with it.
 *
 * The creator shares one texture and then keeps creating and releasing shared textures of its own.
 * The opener, another process, opens and releases the shared texture OPENS times.  Every open has to
 * succeed and show the creator's colour.
 *
 * Usage: sharebusytest              (creator; starts the opener itself)
 *        sharebusytest open <handle> (opener; started by the creator)
 * SHAREBUSYTEST_OPENER names the opener's executable (for the other bitness); default: this one.
 * Uses only documented Windows APIs, nothing driver specific.
 *
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OPENS 24000
#define SHARED_SIDE 256
#define BUSY_SIDE 64
#define OPENER_TIMEOUT_MS 120000
static const float SHARED_COLOUR[4] = { 0.25f, 0.5f, 0.75f, 1.0f };

static int
report_step(const char *step, HRESULT hr)
{
    printf("[%s] %s 0x%08lx\n", SUCCEEDED(hr) ? "PASS" : "FAIL", step, (unsigned long)hr);
    return SUCCEEDED(hr);
}

static HRESULT
create_device(ID3D11Device **device, ID3D11DeviceContext **context)
{
    return D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, device, NULL, context);
}

static D3D11_TEXTURE2D_DESC
shared_texture_desc(UINT side)
{
    D3D11_TEXTURE2D_DESC desc = { 0 };
    desc.Width = side;
    desc.Height = side;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    return desc;
}

/* ---- the opener ---- */

/* the first pixel of an opened texture, read back through a staging copy */
static HRESULT
first_pixel(ID3D11Device *device, ID3D11DeviceContext *context, ID3D11Texture2D *texture, uint8_t rgba[4])
{
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(texture, &desc);
    desc.Width = desc.Height = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = NULL;
    HRESULT hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &staging);
    if (FAILED(hr))
        return hr;
    const D3D11_BOX box = { 0, 0, 0, 1, 1, 1 };
    ID3D11DeviceContext_CopySubresourceRegion(context, (ID3D11Resource *)staging, 0, 0, 0, 0, (ID3D11Resource *)texture, 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped;
    hr = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr)) {
        memcpy(rgba, mapped.pData, 4);
        ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
    }
    ID3D11Texture2D_Release(staging);
    return hr;
}

static int
shows_the_shared_colour(const uint8_t rgba[4])
{
    for (int i = 0; i < 4; i++) {
        const int expected = (int)(SHARED_COLOUR[i] * 255.0f + 0.5f);
        if (abs((int)rgba[i] - expected) > 2)
            return 0;
    }
    return 1;
}

static int
run_opener(HANDLE shared)
{
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    if (!report_step("opener: D3D11CreateDevice", create_device(&device, &context)))
        return 1;
    HRESULT hr = S_OK;
    unsigned opened = 0, wrong_colour = 0;
    for (; opened < OPENS && SUCCEEDED(hr); opened++) {
        ID3D11Texture2D *texture = NULL;
        hr = ID3D11Device_OpenSharedResource(device, shared, &IID_ID3D11Texture2D, (void **)&texture);
        if (FAILED(hr))
            break;
        /* reading every open back would leave the creator little time to be busy in */
        if (opened % 64 == 0) {
            uint8_t rgba[4] = { 0 };
            hr = first_pixel(device, context, texture, rgba);
            if (SUCCEEDED(hr) && !shows_the_shared_colour(rgba))
                wrong_colour++;
        }
        ID3D11Texture2D_Release(texture);
    }
    char step[96];
    snprintf(step, sizeof(step), "opener: %u of %d opens of the shared texture succeeded", opened, OPENS);
    int ok = report_step(step, hr);
    if (ok) {
        printf("[%s] opener: %u of the opens read back showed another colour\n", wrong_colour ? "FAIL" : "PASS", wrong_colour);
        ok = !wrong_colour;
    }
    if (ok)
        ok = report_step("opener: GetDeviceRemovedReason", ID3D11Device_GetDeviceRemovedReason(device));
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    return ok ? 0 : 1;
}

/* ---- the creator ---- */

static HRESULT
start_opener(HANDLE shared, PROCESS_INFORMATION *opener)
{
    char exe[MAX_PATH], command[2 * MAX_PATH];
    if (!GetEnvironmentVariableA("SHAREBUSYTEST_OPENER", exe, sizeof(exe)))
        GetModuleFileNameA(NULL, exe, sizeof(exe));
    snprintf(command, sizeof(command), "\"%s\" open %llu", exe, (unsigned long long)(uintptr_t)shared);
    STARTUPINFOA startup = { sizeof(startup) };
    if (!CreateProcessA(NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &startup, opener))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

/* create and release shared textures until the opener is done; how many, or a failure */
static HRESULT
stay_busy_until(HANDLE opener_done, ID3D11Device *device, ID3D11DeviceContext *context, unsigned *created)
{
    const D3D11_TEXTURE2D_DESC desc = shared_texture_desc(BUSY_SIDE);
    const DWORD give_up = GetTickCount() + OPENER_TIMEOUT_MS;
    while (WaitForSingleObject(opener_done, 0) == WAIT_TIMEOUT) {
        ID3D11Texture2D *textures[4] = { NULL };
        for (int i = 0; i < 4; i++) {
            const HRESULT hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &textures[i]);
            if (FAILED(hr))
                return hr;
            ++*created;
        }
        for (int i = 0; i < 4; i++)
            ID3D11Texture2D_Release(textures[i]);
        ID3D11DeviceContext_Flush(context);
        if ((LONG)(GetTickCount() - give_up) > 0)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    }
    return S_OK;
}

static int
run_creator(void)
{
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11RenderTargetView *view = NULL;
    IDXGIResource *resource = NULL;
    HANDLE shared = NULL;
    HRESULT hr = create_device(&device, &context);
    if (!report_step("creator: D3D11CreateDevice", hr))
        return 1;
    const D3D11_TEXTURE2D_DESC desc = shared_texture_desc(SHARED_SIDE);
    hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &texture);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)texture, NULL, &view);
    if (SUCCEEDED(hr)) {
        ID3D11DeviceContext_ClearRenderTargetView(context, view, SHARED_COLOUR);
        ID3D11DeviceContext_Flush(context);
        hr = ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource, (void **)&resource);
    }
    if (SUCCEEDED(hr))
        hr = IDXGIResource_GetSharedHandle(resource, &shared);
    int ok = report_step("creator: create, clear and share a texture", hr);
    PROCESS_INFORMATION opener = { 0 };
    ok = ok && report_step("creator: start the opener", start_opener(shared, &opener));
    if (ok) {
        unsigned created = 0;
        char step[96];
        hr = stay_busy_until(opener.hProcess, device, context, &created);
        snprintf(step, sizeof(step), "creator: created and released %u shared textures meanwhile", created);
        ok = report_step(step, hr);
        if (FAILED(hr))
            TerminateProcess(opener.hProcess, 1);
        DWORD opener_result = 1;
        WaitForSingleObject(opener.hProcess, 5000);
        GetExitCodeProcess(opener.hProcess, &opener_result);
        printf("[%s] creator: the opener reports %s\n", opener_result == 0 ? "PASS" : "FAIL", opener_result == 0 ? "success" : "failure");
        ok = ok && opener_result == 0;
        ok = report_step("creator: GetDeviceRemovedReason", ID3D11Device_GetDeviceRemovedReason(device)) && ok;
        CloseHandle(opener.hThread);
        CloseHandle(opener.hProcess);
    }
    if (resource)
        IDXGIResource_Release(resource);
    if (view)
        ID3D11RenderTargetView_Release(view);
    if (texture)
        ID3D11Texture2D_Release(texture);
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    return ok ? 0 : 1;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int failed;
    if (argc >= 3 && !strcmp(argv[1], "open")) {
        failed = run_opener((HANDLE)(uintptr_t)strtoull(argv[2], NULL, 10));
        printf("opener: %s\n", failed ? "FAIL" : "PASS");
    } else {
        failed = run_creator();
        printf("RESULT: %s\n", failed ? "FAIL" : "PASS");
    }
    return failed;
}
