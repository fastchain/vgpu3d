/*
 * d3d9test - Direct3D 9 smoke test: creates a HAL device on the default adapter, clears the back
 * buffer to a known colour, reads it back with GetRenderTargetData and checks the pixel, then
 * presents for a few seconds.  It ends with a second of one known colour and checks that colour on
 * the composed screen inside the window: windowed D3D9 is a D3D9On12 blt present of a BGRX back
 * buffer, which can render and read back correctly and still never reach DWM.  Reports the adapter
 * description D3D9 sees.  "d3d9test <seconds>" presents longer and reports the process's handle
 * count and reserved-only address space after the first second and at the end (a leak check).
 * "d3d9test <seconds> <samples>" uses a multisampled back buffer; that cannot be read back directly,
 * so the readback goes through a resolved copy.  The last frame is a grid of differently coloured
 * tiles, checked one by one: a frame in the wrong memory layout keeps a plain colour intact.
 * SPDX-License-Identifier: MIT
 */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdlib.h>

/* Address space reserved but not committed, in MiB: leaked mapping windows stay reserved. */
static double
reserved_mib(void)
{
    MEMORY_BASIC_INFORMATION mbi;
    SIZE_T total = 0;
    for (const char *p = NULL; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);
         p = (const char *)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State == MEM_RESERVE)
            total += mbi.RegionSize;
        if ((const char *)mbi.BaseAddress + mbi.RegionSize <= p)
            break;
    }
    return total / 1048576.0;
}

enum { WIDTH = 640, HEIGHT = 480, TILE = 40, COLS = WIDTH / TILE, ROWS = HEIGHT / TILE };

static void
clear_tiles(IDirect3DDevice9 *dev)
{
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            const D3DRECT r = { x * TILE, y * TILE, (x + 1) * TILE, (y + 1) * TILE };
            IDirect3DDevice9_Clear(dev, 1, &r, D3DCLEAR_TARGET, D3DCOLOR_XRGB(x * 16, y * 20, 120), 1.0f, 0);
        }
}

static LRESULT CALLBACK
wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcA(h, m, w, l);
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        printf("[FAIL] Direct3DCreate9\n");
        return 1;
    }
    D3DADAPTER_IDENTIFIER9 id;
    IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id);
    printf("[INFO] adapter: %s (driver %s)\n", id.Description, id.Driver);

    WNDCLASSA wc = { 0, wndproc, 0, 0, GetModuleHandleA(NULL), NULL, LoadCursor(NULL, IDC_ARROW), NULL, NULL,
                     "d3d9test" };
    RegisterClassA(&wc);
    /* topmost: the window check below reads the composed screen */
    HWND hwnd = CreateWindowExA(WS_EX_TOPMOST, "d3d9test", "d3d9test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100,
                                640, 480, NULL, NULL, wc.hInstance, NULL);

    D3DPRESENT_PARAMETERS pp = { 0 };
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    const int samples = argc > 2 ? atoi(argv[2]) : 0;
    pp.MultiSampleType = (D3DMULTISAMPLE_TYPE)samples;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferWidth = WIDTH;
    pp.BackBufferHeight = HEIGHT;
    pp.hDeviceWindow = hwnd;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9 *dev = NULL;
    HRESULT hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                         D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) {
        printf("[FAIL] CreateDevice HAL = 0x%08lx\n", hr);
        return 1;
    }
    printf("[PASS] CreateDevice HAL\n");

    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(64, 128, 191), 1.0f, 0);
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    IDirect3DDevice9_CreateOffscreenPlainSurface(dev, WIDTH, HEIGHT, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL);
    IDirect3DSurface9 *readable = bb;
    hr = S_OK;
    if (samples) {
        readable = NULL;
        hr = IDirect3DDevice9_CreateRenderTarget(dev, WIDTH, HEIGHT, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE,
                                                 &readable, NULL);
        if (SUCCEEDED(hr))
            hr = IDirect3DDevice9_StretchRect(dev, bb, NULL, readable, NULL, D3DTEXF_NONE);
    }
    if (SUCCEEDED(hr))
        hr = IDirect3DDevice9_GetRenderTargetData(dev, readable, sys);
    D3DLOCKED_RECT lr;
    int ok = 0;
    if (SUCCEEDED(hr) && SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
        const unsigned char *px = (const unsigned char *)lr.pBits + 32 * lr.Pitch + 32 * 4; /* BGRX */
        ok = abs(px[2] - 64) <= 1 && abs(px[1] - 128) <= 1 && abs(px[0] - 191) <= 1;
        printf("[%s] readback pixel R=%u G=%u B=%u (expect 64 128 191)\n", ok ? "PASS" : "FAIL", px[2], px[1], px[0]);
        IDirect3DSurface9_UnlockRect(sys);
    } else {
        printf("[FAIL] GetRenderTargetData/LockRect 0x%08lx\n", hr);
    }

    const unsigned seconds = argc > 1 && atoi(argv[1]) > 0 ? (unsigned)atoi(argv[1]) : 3;
    const DWORD start = GetTickCount();
    DWORD end = start + seconds * 1000, handles0 = 0;
    double reserved0 = 0;
    unsigned frames = 0;
    while (GetTickCount() < end) {
        if (!handles0 && GetTickCount() - start >= 1000) {
            GetProcessHandleCount(GetCurrentProcess(), &handles0);
            reserved0 = reserved_mib();
        }
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&msg);
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(frames % 256, 80, 160), 1.0f, 0);
        if (FAILED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) {
            printf("[FAIL] Present\n");
            return 1;
        }
        frames++;
    }
    printf("[PASS] presented %u frames (%.1f fps)\n", frames, frames / (double)seconds);
    if (seconds > 3) {
        DWORD handles1 = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles1);
        printf("[INFO] after 1 s: %lu handles, %.1f MiB reserved; after %u s: %lu handles, %.1f MiB reserved\n",
               handles0, reserved0, seconds, handles1, reserved_mib());
    }

    /* the window must show what was presented, not only render it */
    end = GetTickCount() + 1000;
    while (GetTickCount() < end) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&msg);
        IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(200, 40, 120), 1.0f, 0);
        if (FAILED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) {
            printf("[FAIL] Present\n");
            return 1;
        }
    }
    Sleep(200);
    RECT rc;
    GetClientRect(hwnd, &rc);
    POINT c = { rc.right / 2, rc.bottom / 2 };
    ClientToScreen(hwnd, &c);
    HDC screen = GetDC(NULL);
    COLORREF wpx = GetPixel(screen, c.x, c.y);
    const int shown = abs(GetRValue(wpx) - 200) <= 2 && abs(GetGValue(wpx) - 40) <= 2 && abs(GetBValue(wpx) - 120) <= 2;
    printf("[%s] window pixel R=%u G=%u B=%u (expect 200 40 120)\n", shown ? "PASS" : "FAIL", GetRValue(wpx),
           GetGValue(wpx), GetBValue(wpx));

    /* the same with a pattern; the window scales the frame, so look at the middle of each tile */
    end = GetTickCount() + 1000;
    while (GetTickCount() < end) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE))
            DispatchMessageA(&msg);
        clear_tiles(dev);
        if (FAILED(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL))) {
            printf("[FAIL] Present\n");
            return 1;
        }
    }
    Sleep(200);
    int wrong = 0;
    for (int y = 0; y < ROWS; y++)
        for (int x = 0; x < COLS; x++) {
            POINT m = { (2 * x + 1) * rc.right / (2 * COLS), (2 * y + 1) * rc.bottom / (2 * ROWS) };
            ClientToScreen(hwnd, &m);
            const COLORREF c1 = GetPixel(screen, m.x, m.y);
            wrong += abs(GetRValue(c1) - x * 16) > 2 || abs(GetGValue(c1) - y * 20) > 2 || abs(GetBValue(c1) - 120) > 2;
        }
    ReleaseDC(NULL, screen);
    printf("[%s] window pattern: %d of %d tiles wrong\n", wrong ? "FAIL" : "PASS", wrong, COLS * ROWS);
    return ok && shown && !wrong ? 0 : 1;
}
