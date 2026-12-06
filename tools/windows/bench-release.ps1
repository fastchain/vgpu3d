# Release benchmark round (README table); run one benchmark per call in the interactive session:
#   tools/vgpu-job.sh job.ps1   with job.ps1 = '& C:\vgpu\bench-release.ps1 -Name gm-d3d12'
# Every run saves a mid-run screenshot C:\vgpu\bench\<name>-mid.png (the proof that frames rendered) and
# prints a RESULT line.  GravityMark's score is in C:\vgpu\bench\<name>-score.png (its result screen).
# Names: gm-<api>[-fs] (api d3d12|vk|gl|d3d11; -fs = 3840x2160 fullscreen), furmark-vk|gl,
#        sp-d3d11|gl (Superposition 1080p), heaven-d3d11|gl, heaven-d3d11-fs4k|fs1080, valley-gl,
#        passmark3d (DX9..DX12), clpeak.
# Scores depend on the desktop mode (tools/windows/setmode.ps1) and on the guest display being awake: Windows
# turns it off after 5 idle minutes (a job is not input), DWM stops composing and windowed apps score far
# higher (GravityMark D3D11 30230 instead of 8165).  So every run wakes the display first.
param([Parameter(Mandatory)][string]$Name, [int]$Mid = 45)
$out = 'C:\vgpu\bench'; New-Item -ItemType Directory -Force $out | Out-Null
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
function Shot($file) {
  $b = [Windows.Forms.Screen]::PrimaryScreen.Bounds
  $bmp = New-Object Drawing.Bitmap $b.Width, $b.Height
  [Drawing.Graphics]::FromImage($bmp).CopyFromScreen(0, 0, 0, 0, $bmp.Size)
  $bmp.Save("$out\$file"); $bmp.Dispose()
}
# Start, keep it in the foreground (fg.ps1, no synthetic input; skipped for $proc '': PassMark runs each test in
# a window of its own, and raising its main window makes the test fail with "lost focus"), screenshot after $Mid s, wait.
function Run($exe, $arguments, $dir, $proc, $timeout = 900) {
  Get-Process SystemInfoHelper -EA 0 | Stop-Process -Force  # 3DMark's helper can spin a core
  $t0 = Get-Date
  $p = Start-Process $exe -ArgumentList $arguments -WorkingDirectory $dir -PassThru
  $null = $p.Handle
  $fg = if ($proc) { Start-Process powershell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', 'C:\vgpu\fg.ps1',
        '-Name', $proc, '-TimeoutSec', "$timeout" -WindowStyle Hidden -PassThru }
  Start-Sleep $Mid; Shot "$Name-mid.png"
  if (-not $p.WaitForExit($timeout * 1000)) { "TIMEOUT"; Stop-Process -Id $p.Id -Force }
  if ($fg) { Stop-Process -Id $fg.Id -Force -EA 0 }
  $script:secs = [math]::Round(((Get-Date) - $t0).TotalSeconds)
  $script:exit = $p.ExitCode
  $t0
}
Add-Type 'using System; using System.Runtime.InteropServices; public class VgpuWake {
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, int dx, int dy, uint d, UIntPtr e); }'
[VgpuWake]::mouse_event(1, 5, 5, 0, [UIntPtr]::Zero); Start-Sleep 1; [VgpuWake]::mouse_event(1, -5, -5, 0, [UIntPtr]::Zero); Start-Sleep 4
"driver: " + (Get-CimInstance Win32_VideoController | ? Name -match vgpu).DriverVersion +
  "  desktop: " + [Windows.Forms.Screen]::PrimaryScreen.Bounds.Size
switch -Regex ($Name) {
  '^gm-(d3d12|vk|gl|d3d11)(-fs)?$' {
    $api = $Matches[1]; $fs = [bool]$Matches[2]
    $w, $h = if ($fs) { 3840, 2160 } else { 1920, 1080 }
    $gm = 'C:\Program Files\GravityMark\bin'
    Remove-Item "$out\$Name-score.png" -EA 0
    $a = @('-temporal', '1', '-fps', '1', '-info', '1', '-benchmark', '1', '-close', '1', '-fullscreen', $(if ($fs) { '1' } else { '0' }),
           '-width', "$w", '-height', "$h", '-vsync', '0', "-$api", '-image', "$out\$Name-score.png")
    $null = Run "$gm\GravityMark.exe" $a $gm 'GravityMark'
    "RESULT $Name exit=$exit $secs s score image: $(Test-Path "$out\$Name-score.png")"
  }
  '^furmark-(vk|gl)$' {
    $fm = 'C:\bench\FurMark2'; $csv = "$fm\_scores.csv"; $n0 = (Get-Content $csv -EA 0).Count
    $null = Run "$fm\furmark.exe" @('--demo', "furmark-$($Matches[1])", '--p1080', '--no-score-box') $fm 'furmark'
    "RESULT $Name exit=$exit $secs s"; Get-Content $csv -EA 0 | Select -Skip $n0
  }
  '^sp-(d3d11|gl)$' {
    $api = @{ d3d11 = 'direct3d11'; gl = 'opengl' }[$Matches[1]]
    $bin = 'C:\bench\Superposition\bin'
    $a = @('-preset', '0', '-video_app', $api, '-shaders_quality', '2', '-textures_quality', '2', '-dof', '1', '-motion_blur', '1',
           '-video_vsync', '0', '-video_mode', '-1', '-console_command', '"world_load superposition/superposition && render_manager_create_textures 1"',
           '-project_name', 'Superposition', '-video_debug', '0', '-video_fullscreen', '0', '-video_width', '1920', '-video_height', '1080',
           '-video_refresh', '0', '-sound_app', 'null', '-data_path', '../', '-engine_config', '../data/superposition/unigine.cfg',
           '-system_script', 'superposition/system_script.cpp', '-extern_plugin', 'GPUMonitor', '-mode', '2')
    $t0 = Run "$bin\superposition.exe" $a $bin 'superposition' 1500
    "RESULT $Name exit=$exit $secs s"
    Get-ChildItem "$env:USERPROFILE\Superposition" -Recurse -File -EA 0 | ? { $_.LastWriteTime -gt $t0 } |
      % { Get-Content $_.FullName | Select-String -Pattern '(?i)fps|score' | Select -Last 8 | % { "   $($_.Line.Trim())" } }
  }
  '^(heaven|valley)-(d3d11|gl)(-fs4k|-fs1080)?$' {
    $bench = (Get-Culture).TextInfo.ToTitleCase($Matches[1]); $api = @{ d3d11 = 'direct3d11'; gl = 'opengl' }[$Matches[2]]
    $full = [bool]$Matches[3]; $w, $h = switch ($Matches[3]) { '-fs4k' { 3840, 2160 } default { 1920, 1080 } }
    $root = "C:\bench\$bench"
    $cfg = if ($bench -eq 'Heaven') { '../data/heaven_4.0.cfg' } else { '../data/valley_1.0.cfg' }
    $scr = if ($bench -eq 'Heaven') { 'heaven/unigine.cpp' } else { 'valley/unigine.cpp' }
    $a = @('-project_name', $bench, '-data_path', '../', '-engine_config', $cfg, '-system_script', $scr, '-sound_app', 'null',
           '-video_app', $api, '-video_multisample', '0', '-video_fullscreen', $(if ($full) { '1' } else { '0' }), '-video_mode', '-1',
           '-video_width', "$w", '-video_height', "$h", '-extern_define', 'PHORONIX,RELEASE,QUALITY_HIGH')
    $null = Run "$root\bin\$bench.exe" $a "$root\bin" $bench
    $log = (Get-Content "$env:USERPROFILE\$bench\log.html" -Raw) -replace '<[^>]+>', ' ' -replace '&nbsp;', ' '
    "RESULT $Name ${w}x$h fps=$([regex]::Match($log, 'FPS:\s+([0-9.]+)').Groups[1].Value) exit=$exit $secs s"
  }
  '^passmark3d$' {
    $pt = 'C:\bench\PerformanceTest'; Remove-Item "$out\passmark3d.txt" -EA 0
    "RUN G3D_DX9`r`nRUN G3D_DX10`r`nRUN G3D_DX11`r`nRUN G3D_DX12`r`nEXPORTTEXT $out\passmark3d.txt`r`nEXIT" | Set-Content "$out\pt3d.ptscript"
    $null = Run "$pt\PerformanceTest64.exe" @('/s', "$out\pt3d.ptscript") $pt '' 1200
    "RESULT $Name exit=$exit $secs s"
    Get-Content "$out\passmark3d.txt" -EA 0 | Select-String -Pattern 'DirectX|3D Graphics Mark|G3D' | % { "   $($_.Line.Trim())" }
  }
  '^clpeak$' {
    $o = & C:\bench\PerformanceTest\clpeak64.exe 2>&1 | Out-String
    $o | Set-Content "$out\clpeak.txt"
    "RESULT clpeak"; $o -split "`r?`n" | ? { $_ -match 'Device|bandwidth|float\b|half\b|: \s*[0-9.]+' } | Select -First 40
  }
  default { "unknown benchmark $Name" }
}
