# CLAUDE.md: notes for AI agents working in this repo

Windows 11 guest GPU driver for QEMU/KVM virtio-gpu: a WDDM kernel driver plus Venus (Vulkan),
Triton DDI + DXVK (D3D10/11) and Zink (OpenGL) user-mode drivers, 64- and 32-bit.
Start with `README.md`, then `docs/SETUP.md`, then `docs/STATUS.md` (newest sections at the end).

## Ground rules

- **Plan first.** Show a numbered plan and get explicit approval before plan-level changes or new
  components. Small fixes inside an approved step don't need a new plan.
- **Commit only when asked.** Never push. Third-party trees get local branches only.
- **Mesa** (`mesa/`, `upstream/triton/mesa/`): follow its AGENTS.md. Never open MRs or comments
  upstream. Commits you write need the trailer `Generated-by: LLM`. Don't touch the directories
  that AGENTS.md lists as AI-restricted.
- **No personal data in the repo:** host IPs, SSH users/ports/key names, MACs, UUIDs, home paths,
  emails, credentials. Use placeholders or environment variables (e.g. `VGPU_SSH`). Before
  committing, check with `git grep`.
- Keep `patches/*.patch` in sync with the third-party branches:
  ```sh
  git -C mesa diff 7d52dbb HEAD > patches/mesa-venus-windows-vgpu.patch
  git -C upstream/dxvk diff v3.1.1 HEAD > patches/dxvk-vgpu.patch
  git -C upstream/triton/mesa diff $(git -C upstream/triton/mesa merge-base HEAD neptune) HEAD > patches/triton-mesa-vgpu-m1.patch
  git -C upstream/vkd3d-proton diff v3.1 HEAD > patches/vkd3d-proton-vgpu.patch
  git -C upstream/vkd3d-proton/subprojects/dxil-spirv diff > patches/vkd3d-proton-dxil-spirv.patch  # submodule, kept uncommitted
  git -C upstream/clvk diff 5aa061c HEAD > patches/clvk-vgpu.patch
  ```

## Architecture (where the code lives)

```
D3D12 → Triton DDI + vkd3d-proton ┐   D3D9 → Windows D3D9On12 → our D3D12
D3D10/11 → Triton DDI + DXVK ─────┤   (DXVK/vkd3d-proton run in-process inside the UMD)
OpenGL → Zink, OpenCL → clvk ─────┼→ Mesa Venus ICD (vulkan_virtio.dll, D3DKMT backend)
Vulkan → vulkan-1 ────────────────┘     → viogpu3d.sys (WDDM 2) → virtio-gpu → host virgl_render_server
```

- Most user-mode code is **not in this repo**: it lives in third-party trees (`mesa/`, `upstream/triton/mesa`,
  `upstream/dxvk`, `upstream/vkd3d-proton`, `upstream/clvk`), which are only recorded here as `patches/*.patch`.
  Those trees, `toolchain/` (WDK/SDK headers, `cl.sh`) and `out/` live in this checkout but are git-ignored.
  Everything the build and the tests need belongs under `/workspace`; the old `/driver` tree is abandoned.
- Every build script hardcodes `R=/workspace/driver` as the tree root, so `/workspace/driver` is a symlink to
  `/workspace` (git-ignored; recreate it with `ln -s /workspace /workspace/driver`). The `mesa/` worktree and the
  `build/incfix` links resolve through it too.
- In-repo code: `src/kmd3d/viogpu/viogpu3d/` (the KMD; `common/` = virtio-gpu queues/PCI, `shared/` = UMD↔KMD
  header and logging), `src/kmd3d-inf/` (INF + ICD manifests), `src/umd3d/` (Triton→DXVK/vkd3d-proton backend glue),
  `src/installer/` (NSIS), `src/umd/` (guest test programs), `tools/windows/` (guest install/test/bench scripts).
- The rest of `src/kmd3d/` is the vendored virtio-win tree; `src/kmd/` is the old phase-1 display-only driver.
  `viogpu3d/BUILDING.md` is upstream's Visual Studio/Neptune guide and doesn't apply. Our KMD build is
  `build/build_kmd3d.sh` (clang-cl + lld-link).
- Releases: version entry in `CHANGELOG.md`, the README badge/benchmarks, and a `docs/STATUS.md` section.

## Building

- `build/package_kmd3d.sh` builds the kernel driver and both UMDs and produces `out/vgpu3d-m1.zip`.
  It **fails if a binary wasn't rebuilt**, so never work around that check.
- `build/package_kmd3d.sh release` is the release package: NDEBUG kernel driver with only error prints
  compiled in, INF `DebugLevel=2`, and NDEBUG Venus/Zink from `VGPU_RELEASE=1` builds (`out/*-rel`).
  Without `release` you get the debug package (asserts, INF `DebugLevel=4` = information traces), which
  is the one to use while debugging. DXVK logs only when `DXVK_LOG_LEVEL` is set.
- `build/build_installer.sh [--package]` wraps the staged package into the NSIS installer
  `out/vgpu3d-setup-<version>.exe` (needs `makensis`). It refreshes `install.ps1`/`uninstall3d.ps1` in the
  package, so script fixes need no full rebuild. Test it with `/S` over SSH; the GUI needs the `vgpu-run` task.
- Third-party builds take an optional `32` argument for the WOW64 variant:
  `build_triton_venus.sh`, `build_dxvk.sh`, `build_vkd3d.sh`, `build_umd.sh`, `build_gl.sh`.
- After a container or session restart, apt packages may be gone. Check
  `which x86_64-w64-mingw32-gcc-posix i686-w64-mingw32-gcc-posix clang-cl-19 meson ninja`.
  After reinstalling the toolchain, **delete the meson build dirs (`out/*-build`)**: a partial
  rebuild mixing old and new objects produced a DLL that failed to load (error 1114).
- Builds pipe through `grep`/`tail`, so check that output files really have new timestamps.

## Tests

- Host-side: `build/run_tests.sh` (ABI struct-layout test, clang) and `tests/abi32/check.sh` (32- vs 64-bit DWARF
  layout of `wddm_hw.h`).
- Guest test programs (`src/umd/*`): `build/build_tests.sh` → `out/tests64/` (64- and 32-bit), plus `gltest` from
  `build_gl.sh`. The whole regression suite is `tools/windows/suite.ps1` (43 tests, a PASS/FAIL table, screenshots
  of the windowed tests): copy the exes to `C:\vgpu\suite` and run it with `tools/vgpu-job.sh` (below).
  `d3d9test` checks the composed screen inside its window, so it catches frames that render but never reach DWM.

## The UMD ↔ KMD ABI

- Shared structs live in `upstream/triton/mesa/src/virtio/virtio-gpu/wddm_hw.h`, mirrored in
  `src/kmd3d/viogpu/shared/viogpum.h`. Keep the two identical.
- The ABI must stay pointer-size neutral (`VIOGPU_UM_PTR`/`VIOGPU_UM_HANDLE` are 64-bit).
  After changing it, run `tests/abi32/check.sh`.
- UMD-created allocations need a `VIOGPU_CREATE_ALLOCATION_EXCHANGE_EX` lookup cookie. Without
  one, `DxgkDdiOpenAllocation` can resolve a stale KMT handle to another process's allocation.
- Under GpuMmu, a TYPE_3D allocation only gets host backing once it has a GPU VA
  (`pfnMapGpuVirtualAddressCb`). vrend's "Illegal resource" in `transfer_iov` also means
  "no guest backing".

## Testing in the Windows VM

- Reach the guest over SSH. The connection details are environment-specific (`VGPU_SSH`), so
  ask the user and don't hardcode them. The guest shell is PowerShell 5.1. Use `scp -O` (legacy
  protocol) if SFTP is broken. For multi-line scripts, write a file, copy it over, and run it
  with `powershell -File`.
- GUI and GPU tests must run in the interactive session (session 0 sees no display adapter).
  `VGPU_SSH="<ssh args> <user>@<host>" tools/vgpu-job.sh job.ps1 [timeout] [files...]` copies the files, runs
  the script through the scheduled task `vgpu-run` (`tools/windows/run1.ps1`, `runjob.ps1`) and prints
  `C:\vgpu\job.txt`. Install a staged package over plain SSH with `tools/windows/install-zip.ps1`.
- Session 0 also sees no window titles: check for the user's open apps (Fusion is often open, maximized) with a
  screenshot, not `Get-Process` over SSH. A window behind them makes screen-pixel checks fail.
- Installing or reinstalling the driver restarts the adapter. With builds before 1.0.26313.15979 loaded, **every app holding a GPU
  device crashes** (Explorer, DWM, Fusion). Close the user's apps first, or say so.
- Logs:
  - Guest: DbgView writes `C:\vgpu\dbg.log`. It grows without limit, so rotate it.
  - Host QEMU/virgl: `/var/log/libvirt/qemu/<domain>.log`. If it is mounted into the
    container, read it with `sudo -n`.
- Screenshots (`C:\vgpu\shot.ps1`) are the only proof a frame rendered: a white or black window
  can still produce benchmark scores. Check a mid-run screenshot for every benchmark.

## Benchmark hygiene

- Before measuring, list the guest's environment variables:
  `^(VN_|MESA|ZINK|DXVK|GALLIUM|VGPU)`. Leftover `VN_PERF`/`VN_DEBUG` debug settings once made
  every Venus call synchronous and skewed all results.
- Compare runs only at the **same desktop resolution**: the CPU display path scales with desktop size
  (Steel Nomad 2300 on a 4K desktop, 3084 on 1080p). Switch modes with `tools/windows/setmode.ps1`.
- The guest display must be **awake**: Windows turns it off after 5 idle minutes and a `vgpu-run` job is not
  input. With it asleep DWM stops composing and windowed scores jump (GravityMark D3D11 30230 vs 8165, FurMark
  OpenGL 8771 vs 5900); exclusive fullscreen gets slower. `bench-release.ps1` wakes it before each run.
- Benchmarks such as GravityMark cancel on any input. Ask the user not to touch the VM window.
- Runners:
  - `tools/windows/unigine-run.ps1` (Heaven/Valley, Phoronix automation define)
  - `tools/windows/bench3.ps1` (FurMark 2, GravityMark)
  - `tools/fusion-bench/bench.sh` (Autodesk Fusion via MCP)
- Known issues to keep in mind:
  - DX9 comes from Windows' D3D9On12 on our D3D12; OpenCL is clvk (64-bit, `build/build_clvk.sh`, two-stage
    LLVM build) registered as OpenCLDriverName (never install the MS Compatibility Pack: Dozen <-> our D3D12
    deadlocks Vulkan). DX12 is vkd3d-proton; ExecuteCommandLists returns at once and a per-queue gate keeper orders fences and presents
    behind the work (docs/STATUS.md, "D3D12 queue gates released by user mode").
  - `VgpuBootGuard` (VioGpu3D service key) holds the driver's start time until 45 s of uptime. If it is still
    set at the next boot and Windows recorded no clean shutdown after it, DriverEntry refuses to load (Code 37,
    0xC0000001, guard = 2); install.ps1 resets it.
  - Superposition D3D11 renders darker, harder shadows than its OpenGL path. Investigated and closed as
    not a driver bug (docs/STATUS.md); don't reopen without a native-Windows reference.
  - Fullscreen tests need the app in the foreground: run `C:\vgpu\fg.ps1 -Name <process>` beside it.
    A GDI screenshot shows only DWM's black desktop while a blt-model app owns exclusive fullscreen;
    the frames go through the framebuffer copy (check the "fb async frame ... centre=" log lines).
  - Never kill DbgView while apps run: a dead DbgView that still owns DBWIN_BUFFER makes every
    OutputDebugString block (looks like a driver hang inside OpenAdapter/present).
  - Stuck GPU queue: `VN_VGPU_TRACE_SUBMIT=C:\vgpu\vn-trace.txt` logs every Venus submit's semaphores.
  - 3DMark (Steam demo): the first launch shows a UAC prompt on the secure desktop (screenshots fail and
    nothing in the user session can click it). Accept it from the hypervisor: `virsh send-key <domain>
    KEY_LEFTALT KEY_Y` once `consent.exe` is running. Start runs from the GUI, watch with `3dmark-watch.ps1`. The workload's vkd3d-proton log lands in `Documents\3DMark\3DMark.log`. After
    killing 3DMark, also kill its `javaw.exe`, or Steam keeps the game "running" and refuses to relaunch it.
  - Driver changes that touch shared (external-memory) images can crash DWM in a loop (viewer: "display not
    active"); check `Dwminit` events in the Application log right after installing.
