# Changelog

## Unreleased

### Fixed
- **NVIDIA hosts: windows of some widths hung their GPU process, with Xid 69 in the host log.** Start search showed
  only its loading state for minutes after login. NVIDIA renders into linear images only when a row is a multiple of
  128 bytes, but its Vulkan driver lays shareable images out with 32-byte rows, so e.g. a 961 pixel wide window
  failed on its first frame. Venus now requests a padded row for such images; the others are created as before.
- **Direct3D 9 windows with anti-aliasing stayed black.** The frame was rendered but never presented: the
  single-sample copy that a multisampled back buffer is resolved into could not be created. It now is, and goes
  through the same path as frames without anti-aliasing.

## 1.0.26360.2142 (2026-12-26)

Installer: `vgpu3d-setup-1.0.26360.2142.exe`. Intel host support (Meteor Lake and later, Mesa ANV), on top of
1.0.26340.12530.

Found and fixed while bringing the driver up on an Intel Arc iGPU (Meteor Lake, Mesa ANV 26.2, QEMU 11.1.3,
Windows 11 LTSC 2024). The regression suite passes 27 of 27 on that host.

### Fixed
- **Intel hosts (Meteor Lake and later): every wait stalled, DWM hung, the console stayed blank.** These CPUs do
  not share their last-level cache with the GPU, ANV gives exportable memory (all Venus device memory) a page
  attribute without CPU-cache snooping, and QEMU maps it for the guest with cached pages: guest and GPU did not see
  each other's writes, so Venus fence and semaphore feedback never appeared signalled. The Vulkan driver now
  measures this when a device is created and, on such a host, maps device memory write-combined (new
  guest-private blob flag `VIOGPU_BLOB_FLAG_MAP_WC`; needs `-accel kvm,honor-guest-pat=on` on Intel CPUs). When
  the hypervisor ignores the guest PAT as well, it logs an error and flushes its feedback slots explicitly, so the
  desktop still comes up. See docs/SETUP.md 2.4.
- **Intel hosts: host-side fix for the same problem, and for slow GPU writes.**
  `tools/host/mesa-anv-vgpu-export.patch` + `tools/host/build-anv.sh` build a private ANV for QEMU that allocates
  exportable memory CPU-coherent and without the "displayable" cache policy (opt-in, `ANV_VGPU_EXPORT=mocs,pat`).
  The guest then uses ordinary mappings and no QEMU option is needed. GravityMark 1080p on an Arc iGPU (185H),
  Vulkan: 2.5 fps with the stock host driver, 30 fps with the patched one (the policy made one compute pass
  16 times slower).
- **Per-frame copies out of write-combined memory** (framebuffer and blt presents, including the RGBA-to-BGRA
  one, Vulkan/GL window presents) use streaming loads. FurMark 2 (Vulkan, 1080p) on the Arc iGPU with the stock
  host driver: 274 -> 1408 points.
- **Direct3D 11 and 12 device creation failed (0x887a0020) on Intel hosts.** ANV renders `R32G32B32_FLOAT` but not
  its `_UINT`/`_SINT` siblings, which split the typeless family the runtime validates. A split family no longer
  reports multisampling.
- **Vulkan failed outside the console session** (services, SSH, RDP): `vkCreateInstance` returned
  `VK_ERROR_DEVICE_LOST` before a host context existed, because the adapter was looked up with
  `EnumDisplayDevices`/`CreateDC`. It is now found with `D3DKMTEnumAdapters2` (issue #2).
- **Blue screen (0x7E in `VioGpuAdapter::HWInit`) when the host renderer is down**, e.g. QEMU's seccomp sandbox
  blocking the Venus render server: the adapter now fails to start with an error instead.
- **Installer did not continue after the test-signing reboot**: the RunOnce entry pointed at `sysnative`, which
  64-bit processes cannot resolve. Silent installs now exit 3010 when a reboot is needed.
- **Intel hosts: GravityMark Vulkan hung, GravityMark Direct3D 12 ended with a black result image or crashed in
  the Vulkan driver** (host log: `vkQueueSubmit2 resulted in CS error`; host kernel: `Fence expiration time out`,
  sometimes `GPU HANG`). Venus copies query results into its feedback buffer with
  `VK_QUERY_RESULT_WAIT_BIT`, which ANV turns into a GPU-side wait on the query's availability; for some
  pipeline-statistics queries that wait never ended, and i915 cancelled the job after 20 s and later banned the
  context. On an ANV host the copy is now recorded without the wait bit. Build 1.0.26359.44143: 13 GravityMark
  runs (Vulkan, Direct3D 12, OpenGL, Direct3D 11; window and 4K fullscreen) without a host kernel event.
- **Fence and semaphore waits recover when feedback does not arrive.** A wait that has made no progress for 250 ms
  (then every second) re-reads its feedback slot past the CPU cache and asks the host; if the host reports the
  fence or counter signalled, the slot is repaired and an error is logged (`VN_VGPU_STALL_LOG=<file>` logs every
  check).
- **DirectML through ONNX Runtime aborted (clpeak 3.1.1 `--onnx`), and the host's render server crashed.**
  vkd3d-proton 3.1 translates the DXIL `UDiv` operation (quotient and remainder) into calls of a helper built for
  the result structure instead of the operand type; the SPIR-V is invalid and the host's Intel driver crashed
  compiling it, after which the guest process aborted on the dead ring. `patches/vkd3d-proton-dxil-spirv.patch`
  carries the fix dxil-spirv has upstream; `build/package_fixed.sh` now rebuilds vkd3d-proton.
- **PassMark 12 "Space Battle" (Unity 6, Direct3D 12) stopped with "Device failed error (80004005)".** Unity ends
  its render pass with a multisample resolve that has a source rectangle; the D3D12 runtime rejects that on a
  device that reports no programmable sample positions, which is what vkd3d-proton reports. The driver now reports
  tier 1. Arc iGPU: 14.0 fps.
- `install.ps1` restarts an adapter the boot guard left at Code 37, warns when the host has no working Vulkan
  driver, and warns when the host GPU's memory cannot be read coherently (`tools\vgpuvram.exe`).

### Measured
Build 1.0.26359.45520 on the Arc iGPU (Core Ultra 9 185H, patched host ANV, 1920x1200 desktop), one run each on
an otherwise idle host, no host kernel event during the run:

| Benchmark | Vulkan | Direct3D 12 | OpenGL | Direct3D 11 |
|---|---|---|---|---|
| GravityMark 1080p window | 4851 | 4327 | 5020 | 3336 |
| GravityMark 4K fullscreen | 2959 | 2653 | 2957 | 2405 |
| FurMark 2 1080p | 1419 | | 1315 | |
| Superposition 1080p, high quality | | | 2088 | 1746 |
| Heaven 1080p window (fps) | | | 29.9 | 27.4 |
| Valley 1080p window (fps) | | | 23.8 | |

Heaven Direct3D 11 fullscreen: 53.1 fps at 1080p, 10.5 fps at 4K. PassMark 12 3D Mark: 4268 (Space Battle 14.0,
Mandelbrot 15.9, N-Body Gravity 20.0 fps). Scores of the same build moved by up to 10 % between runs
(GravityMark 4K Vulkan 2908 to 3373), and by far more when anything else used the host GPU.

Build 1.0.26360.2142 on the NVIDIA RTX 4090 host (3840x2160 desktop, display awake): regression suite 27 of 27,
`vgpuvram` reports `host vendor=0x10de memory=coherent`. GravityMark 1080p window Direct3D 12 / Vulkan / OpenGL /
Direct3D 11: 26697 / 19259 / 14876 / 8373; 4K fullscreen 11129 / 5415 / 4761 / 3981. FurMark 2 Vulkan 7360,
OpenGL 6343. Heaven Direct3D 11 71.2, OpenGL 59.7 fps; Valley OpenGL 93.9 fps. Superposition Direct3D 11 7297,
OpenGL 10077. All within run-to-run noise (about 5 %) of 1.0.26340.12530 measured two days earlier. This build
was not run on the Intel host; the Intel numbers above are from 1.0.26359.45520.

### Known limitations
- On Intel hosts CPU readbacks of GPU memory (D3D11 `Map(READ)`, screenshots) are slower than on hosts with cached
  host-visible memory.
- `virsh screenshot` (QMP `screendump`) reports "no surface" while the driver scans out: QEMU cannot dump a GL
  scanout. Use the SPICE viewer or a guest-side capture.
- Direct3D 12 reports programmable sample positions tier 1 without implementing them: `SetSamplePositions` has
  no effect and rendering uses the standard positions (see the Space Battle fix above).
- Open, same host: clpeak 3.1.1 sometimes crashes at the start of its DirectML section (access violation in
  vkd3d-proton's DXIL bitcode reader, `LLVMBC::BitcodeReader::decodeAbbrevParam`). Seen in 2 of 3 runs inside
  the full benchmark sequence (after Superposition OpenGL), in none of 17 starts on their own; the OpenCL
  section before it completes.
- Open, same host: about once in several GravityMark Vulkan runs one fence signal is not seen by the guest although
  the host reports the fence signalled and logs no error. The wait check above repairs it; the cause is not known.

## 1.0.26340.12530 (2026-12-06)

Installer: `vgpu3d-setup-1.0.26340.12530.exe`.

### Fixed
- **Direct3D 9 windows** showed nothing (black) while the app rendered correctly: windowed D3D9 apps, which Windows
  runs through D3D9On12, now show their frames, 64- and 32-bit (reported with SiglusEngine games, PR #1 by
  eplightning). Turn the new present path off with `HKLM\SOFTWARE\vgpu` `Blt12`=0 (DWORD) or `VGPU_BLT12=0`.
- **Vulkan memory mappings and event handles leaked** in long-running apps, and 32-bit apps could run out of
  address space (found in the same PR). Every freed mapped buffer kept its address range reserved: 400 x 4 MiB
  allocate / map / free cycles left 1.6 GiB reserved and 1600 handles open; now nothing is left. The fix is a new
  driver call that drops only the app's own mapping and waits for nothing, so it costs no frame rate.
- After two quick restarts in a row (as Windows Update does) the driver no longer refuses to load at the next boot
  (Code 37).

### Added
- Test `vkmapleak` (mapping and handle leak check) in the regression suite, now 27 tests; the suite, the job
  runner and the benchmark scripts live in the repository (`tools/`).

### Known limitations
- Scores depend on the guest's desktop resolution and on its display being awake, more than on the driver
  version: 3DMark Steel Nomad gives 3084 on a 1920x1080 desktop and about 2300 on 3840x2160. With the guest
  display asleep (Windows turns it off after 5 idle minutes) windowed apps run much faster, e.g. GravityMark
  Direct3D 11 at 181 fps instead of 49 fps: composing and showing the desktop is the bottleneck for windowed
  Direct3D 11 apps.
- Opening the first D3D9 window right after a driver update without a reboot can fail to show the window; reboot
  after updating.

## 1.0.26313.18562 (2026-11-09)

Installer: `vgpu3d-setup-1.0.26313.18562.exe`.

### Added
- **DirectX Raytracing (DXR 1.1)** for Direct3D 12 apps, 64- and 32-bit. Windows, DXGI and apps now see ray tracing
  tier 1.1 (3DMark's DXR detection reports it too); DXR pipelines, inline ray queries, acceleration-structure
  compaction and AddToStateObject are verified ray by ray. It runs on vkd3d-proton and the host GPU's Vulkan ray
  tracing. Turn it off with `HKLM\SOFTWARE\vgpu` `DxrTier`=0 (DWORD) or `VGPU_DXR=0`.
- **Vulkan ray tracing** (acceleration structures, ray tracing pipelines, ray queries) is verified as well:
  3DMark Solar Bay scores 6558 (RTX 4090 host).
- Test programs `rttest` (Vulkan) and `dxrtest` (D3D12, 64/32-bit) for ray tracing.

### Known limitations
- No DXR title or benchmark was available for testing beyond our own tests (3DMark Port Royal and Speed Way are not in
  the free demo). Ray tracing performance in real games is unmeasured.

## 1.0.26313.15979 (2026-11-09)

Installer: `vgpu3d-setup-1.0.26313.15979.exe`. Ideas adopted from the Yttrium project (re-implemented, no code
copied; see README credits).

### Fixed
- **Driver updates and adapter restarts no longer crash apps or the desktop.** Installing a driver update,
  disabling/enabling the adapter or a GPU-timeout recovery used to crash DWM, Explorer, the Start menu and every
  running D3D11/D3D12/Vulkan app. Apps now get the regular "device removed / device lost" error (and can
  recreate their device or exit), DWM, the taskbar and the desktop keep running and drawing, and new apps start
  normally right away. When the adapter stops, the driver keeps each app's GPU memory views reserved instead of
  freeing them, so a late write from an app thread can no longer land in memory the app has since reused (this
  corrupted DWM's heap).
- **Tearing in Vulkan and OpenGL windows** (e.g. GravityMark-Vulkan, FurMark, Zink apps): they ended with a GDI
  blit into the window, which DWM could show half-written (1–5 % of frames). They now present through a
  flip-model DXGI swap chain: 0 mixed frames in tests, about 4 % lower GravityMark score. IMMEDIATE and MAILBOX
  present modes are now offered. `VGPU_WSI_DXGI=0` (environment) or `HKLM\SOFTWARE\vgpu` `WsiDxgi`=0 (DWORD)
  restores the old path.
- Smaller fixes: a deadlock when opening a shared resource failed, an undersized WSI blit buffer when the host
  rounds memory requirements up, async present keeping pointers to the app's damage rectangles.

### Docs
- Turn off Fast Startup / hibernation in the guest (stale GPU state after a "shutdown" that is really a
  hibernate). README lists every bundled library and source with its authors and licence.

### Known limitations
- Older windowed D3D apps with blt-model swap chains running uncapped: 1–4 % mixed frames remain, more under
  heavy host load (unchanged since 1.0.26313.7767; clean with vsync). 3DMark's SystemInfo still shows the GPU as "not available".

## 1.0.26313.7767 (2026-11-09)

Installer: `vgpu3d-setup-1.0.26313.7767.exe`. From this release on, releases are named by the full driver version.

### Fixed
- **Tearing during fast motion.** Each frame is copied into the guest framebuffer and the host copies it out when it
  processes the transfer, which could be after the next frame had started overwriting the same memory: the host
  then showed a frame that was part old, part new. In a GravityMark run up to ~3% of presents hit this. The driver
  now waits for the host to finish the previous frame before overwriting it (on average well under 1 ms).
- **Tearing in older windowed D3D apps** (legacy blt-model swap chains) running uncapped: their frame was copied
  into DWM's window surface while DWM could be reading it on the host GPU (~17 % of frames mixed). The copy now
  waits while DWM composes; ~1–2 % remain. Cost: such apps' *uncapped* frame rate drops (test window ~400 →
  ~120 fps); apps with vsync or capped at the refresh rate are unaffected. Vulkan windows (GDI blit) still tear
  occasionally.
- **3DMark Steel Nomad (D3D12)** no longer fails with `DXGI_ERROR_DEVICE_REMOVED`. Shareable textures in formats
  the host GPU cannot lay out linearly (e.g. block-compressed) made the host reject the image
  (`VK_ERROR_FORMAT_NOT_SUPPORTED`) and vkd3d-proton removed the device; such images are now created optimal and
  not shareable. Steel Nomad DX12 demo: **2295 points (22.96 fps)** on an RTX 4090 host.

### Added
- **Real video memory size.** Windows, DXGI, dxdiag and Task Manager report the host GPU's memory (24 GB on an
  RTX 4090) as dedicated video memory instead of the ~4 GB host-visible window, so apps budget correctly and
  3DMark stops warning about VRAM. The installer measures it through Vulkan (`tools\vgpuvram.exe`) and stores it
  as `VideoMemoryMB` in the adapter's registry key; `install.ps1 -VramOnly` refreshes it after a host GPU change.

### Known limitations
- As in 1.0.26312. 3DMark's SystemInfo still shows the GPU as "not available": it identifies cards by PCI ID, and
  the adapter is a virtio-gpu device.

## 1.0.26312 (2026-11-08)

First release. Installer: `vgpu3d-setup-1.0.26312.exe`, driver version 1.0.26312.24550.

### APIs
- **Vulkan 1.4**: Mesa Venus ICD over the WDDM driver, 64- and 32-bit.
- **Direct3D 10/11** (feature level 11_1): Triton DDI layer with in-process DXVK, 64- and 32-bit.
- **Direct3D 12**: vkd3d-proton through the same DDI layer, 64- and 32-bit.
- **Direct3D 9**: Windows' D3D9On12 on our D3D12 driver.
- **OpenGL 4.6**: Mesa Zink, 64- and 32-bit.
- **OpenCL 3.0** (64-bit): clvk, registered as the adapter's OpenCL driver. Buffers live in device-local
  memory (clpeak: ~600–690 GB/s, 62–68 TFLOPS fp32 on an RTX 4090). The compute-unit count comes from the
  host GPU's name.
- **DirectML** works on our D3D12.

### Display
- GPU-composited desktop (DWM) with modes up to 5120×2160 and dirty-rectangle framebuffer presents.
- Exclusive fullscreen works (Heaven, Superposition, GravityMark in every API).
- Hardware mouse cursor: the pointer goes through the virtio-gpu cursor queue, so the viewer (SPICE /
  virt-manager) draws it on the host side and it moves as smoothly as on the host. Registry `HWCursor=0` in the
  adapter key turns it off.

### Packaging
- NSIS installer: enables test signing if needed, creates and trusts a local signing certificate, signs and
  installs the driver. It resumes after the reboot and supports silent mode (`/S`), upgrades, downgrades and
  uninstall.
- Release build: NDEBUG kernel driver with error-only tracing (`DebugLevel=2`) and NDEBUG Venus/Zink. DXVK
  writes no log files unless `DXVK_LOG_LEVEL` is set.

### Known limitations
- Test-signed: Secure Boot must be off (not enforced).
- OpenCL is 64-bit only. Never install Microsoft's OpenCL, OpenGL and Vulkan Compatibility Pack (its
  Dozen driver deadlocks with our D3D12).
- Installing or updating the driver restarts the adapter; apps using the GPU restart.
- Light workloads are CPU-bound, and very high desktop resolutions cost CPU.
- Tested on an NVIDIA RTX 4090 host only.
- Superposition's D3D11 path renders darker, harder shadows than its OpenGL path. This was investigated
  (docs/STATUS.md) and is the app's own D3D11 lighting setup, not a driver bug.
