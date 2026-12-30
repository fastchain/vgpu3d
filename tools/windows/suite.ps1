# Regression suite for the installed vgpu3d driver; run in the interactive session (tools/vgpu-job.sh).
# Test programs come from out/tests64 (build/build_tests.sh) and out/gl-win{,32} (build_gl.sh), copied to
# C:\vgpu\suite.  Prints one "== <test>: PASS|FAIL (rc=...)" line per test plus its result lines, and saves
# screenshots of the windowed tests to C:\vgpu\suite\shots.
param([string]$Dir = "C:\vgpu\suite", [int]$LeakSeconds = 120)
$shots = "$Dir\shots"
New-Item -ItemType Directory -Force $shots | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
function Shot($name) {
  $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $bmp = New-Object Drawing.Bitmap $b.Width, $b.Height
  [Drawing.Graphics]::FromImage($bmp).CopyFromScreen(0, 0, 0, 0, $bmp.Size)
  $bmp.Save("$shots\$name.png"); $bmp.Dispose()
}
# Windows turns the display off after 5 idle minutes and a job is not input: with it off DWM stops composing, the
# windowed tests read stale pixels and present at half the rate.  The suite runs longer than that, so every test
# starts with the display woken.
Add-Type 'using System; using System.Runtime.InteropServices; public class VgpuWake {
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, uint d, UIntPtr e); }'
function Wake-Display {
  [VgpuWake]::mouse_event(1, 5, 5, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 200; [VgpuWake]::mouse_event(1, -5, -5, 0, [UIntPtr]::Zero)
}
$results = @()
# Run one test: stdout/stderr to a file, kill after $Timeout s, optional screenshot after $ShotAfter s.
# -Info: a comparison run, reported but not counted.
function T($name, $exe, $arguments = @(), $Timeout = 120, $ShotAfter = 0, $Match = '\[(PASS|FAIL)\]|RESULT|passed|FAIL|PASS',
           [switch]$Info) {
  $out = "$Dir\$name.out"; $err = "$Dir\$name.err"
  Wake-Display
  $p = if ($arguments.Count) { Start-Process $exe -ArgumentList $arguments -PassThru -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err }
       else { Start-Process $exe -PassThru -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err }
  $null = $p.Handle  # cache the handle, or ExitCode stays empty
  if ($ShotAfter) { Start-Sleep -Milliseconds ($ShotAfter * 1000); Shot $name }
  if (-not $p.WaitForExit($Timeout * 1000)) { $p.Kill(); $rc = 'TIMEOUT' } else { $rc = $p.ExitCode }
  $lines = Get-Content $out -EA 0 | ? { $_ -match $Match }
  $ok = ($rc -eq 0) -and -not ($lines -match '\[FAIL\]|RESULT: FAIL')
  if ($Info) { "== ${name} (comparison, not counted): rc=$rc" }
  else {
    $script:results += [pscustomobject]@{ Test = $name; Result = $(if ($ok) { 'PASS' } else { 'FAIL' }); rc = $rc }
    "== ${name}: $(if ($ok) { 'PASS' } else { 'FAIL' }) (rc=$rc)"
  }
  $lines | Select -Last 12 | % { "   $_" }
}

"driver: " + (Get-CimInstance Win32_VideoController | ? Name -match vgpu).DriverVersion
"desktop: " + ([Windows.Forms.Screen]::PrimaryScreen.Bounds.Size)
$envs = [Environment]::GetEnvironmentVariables('Machine').Keys + [Environment]::GetEnvironmentVariables('User').Keys |
        ? { $_ -match '^(VN_|MESA|ZINK|DXVK|GALLIUM|VGPU)' }
"debug env: " + $(if ($envs) { $envs -join ', ' } else { '(none)' })

foreach ($a in 'x86_64', 'i686') {
  T "d3d9test_$a" "$Dir\d3d9test_$a.exe" -ShotAfter 2
  # the same with the BGRX blt path off (VGPU_BLT12=0): the window pixel shows what the old path presents
  $env:VGPU_BLT12 = "0"; T "d3d9test_${a}_blt12off" "$Dir\d3d9test_$a.exe" -ShotAfter 2 -Info; Remove-Item Env:VGPU_BLT12
  T "d3d11test_$a" "$Dir\d3d11test_$a.exe"
  T "d3d12test_$a" "$Dir\d3d12test_$a.exe"
  T "dxrtest_$a" "$Dir\dxrtest_$a.exe"
  T "dsbtest_$a" "$Dir\dsbtest_$a.exe"
  T "blttest_$a" "$Dir\blttest_$a.exe" @('8') -ShotAfter 4
}
T readbacktest "$Dir\readbacktest.exe"
T vkcompute "$Dir\vkcompute.exe"
T vkcompute32 "C:\vgpu\t32\vkcompute32.exe"  # prebuilt: no 32-bit Vulkan import library in out/
T rttest "$Dir\rttest.exe"
# freed Vulkan memory must give its mapping window back (reserved address space stays flat)
T vkmapleak "$Dir\vkmapleak.exe"
T gltest "$Dir\gltest.exe" -ShotAfter 2
T gltest32 "$Dir\gltest32.exe" -ShotAfter 2
T cltest "$Dir\cltest.exe"
T dmltest "$Dir\dmltest.exe"
T sharetest_64-64 "$Dir\sharetest_x86_64.exe"
T sharetest_32-32 "$Dir\sharetest_i686.exe"
$env:SHARETEST_CHILD = "$Dir\sharetest_x86_64.exe"; T sharetest_32-64 "$Dir\sharetest_i686.exe"
$env:SHARETEST_CHILD = "$Dir\sharetest_i686.exe"; T sharetest_64-32 "$Dir\sharetest_x86_64.exe"
Remove-Item Env:SHARETEST_CHILD
# a D3D11 texture shared by NT handle and opened on D3D12: same-process and cross-process, then mixed bitness
T share12test_64 "$Dir\share12test_x86_64.exe"
T share12test_32 "$Dir\share12test_i686.exe"
$env:SHARE12TEST_CONSUMER = "$Dir\share12test_x86_64.exe"; T share12test_32-64 "$Dir\share12test_i686.exe" @('cross')
$env:SHARE12TEST_CONSUMER = "$Dir\share12test_i686.exe"; T share12test_64-32 "$Dir\share12test_x86_64.exe" @('cross')
Remove-Item Env:SHARE12TEST_CONSUMER
# a shared texture opened after its creator released it (only the NT handle keeps it): D3D11 and D3D12 openers
T sharelifetest_64 "$Dir\sharelifetest_x86_64.exe"
T sharelifetest_32 "$Dir\sharelifetest_i686.exe"
$env:SHARELIFETEST_OPENER = "$Dir\sharelifetest_x86_64.exe"; T sharelifetest_32-64 "$Dir\sharelifetest_i686.exe" @('other-process')
$env:SHARELIFETEST_OPENER = "$Dir\sharelifetest_i686.exe"; T sharelifetest_64-32 "$Dir\sharelifetest_x86_64.exe" @('other-process')
Remove-Item Env:SHARELIFETEST_OPENER
# a shared texture opened 24000 times by another process while its creator creates and releases textures
T sharebusytest_64 "$Dir\sharebusytest_x86_64.exe"
T sharebusytest_32 "$Dir\sharebusytest_i686.exe"
$env:SHAREBUSYTEST_OPENER = "$Dir\sharebusytest_x86_64.exe"; T sharebusytest_32-64 "$Dir\sharebusytest_i686.exe"
$env:SHAREBUSYTEST_OPENER = "$Dir\sharebusytest_i686.exe"; T sharebusytest_64-32 "$Dir\sharebusytest_x86_64.exe"
Remove-Item Env:SHAREBUSYTEST_OPENER
# D3D12 ExecuteCommandLists returns before the work is done and fences follow the work: one queue, two queues, presenting
T submittest_64 "$Dir\submittest_x86_64.exe"
T submittest_32 "$Dir\submittest_i686.exe"
# a swap chain that is presented and resized over and over gives its old back buffers' memory back: D3D12 flip, D3D11 flip and blt
T resizetest_64 "$Dir\resizetest_x86_64.exe" -Timeout 180
T resizetest_32 "$Dir\resizetest_i686.exe" -Timeout 180
# long D3D9On12 present run: handle count and reserved address space must stay flat
T d3d9leak_x86_64 "$Dir\d3d9test_x86_64.exe" @("$LeakSeconds") -Timeout ($LeakSeconds + 60) -Match '\[(PASS|FAIL|INFO)\]'
T d3d9leak_i686 "$Dir\d3d9test_i686.exe" @("$LeakSeconds") -Timeout ($LeakSeconds + 60) -Match '\[(PASS|FAIL|INFO)\]'

""
$results | Format-Table -AutoSize | Out-String -Width 200
"summary: $(($results | ? Result -eq PASS).Count) of $($results.Count) passed"
