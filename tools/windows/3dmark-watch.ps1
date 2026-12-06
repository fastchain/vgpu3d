# Watch one 3DMark run started from its GUI (the RUN button is clicked separately): keep the workload in the
# foreground without input (fg.ps1; 3DMark fails a run with "Workload focus lost"), take a mid-run screenshot
# to C:\vgpu\bench\<Tag>-mid.png, wait for the result file and print its name (the score is part of it).
param([string]$Workload = '3DMarkSteelNomad', [string]$Tag = 'steelnomad', [int]$Mid = 70, [int]$TimeoutSec = 420)
$dir = "$env:USERPROFILE\Documents\3DMark"; $t0 = Get-Date
Get-Process SystemInfoHelper -EA 0 | Stop-Process -Force
$t = 0; while (-not (Get-Process $Workload -EA 0) -and $t -lt 120) { Start-Sleep 1; $t++ }
if (-not (Get-Process $Workload -EA 0)) { "workload $Workload did not start"; return }
$fg = Start-Process powershell -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', 'C:\vgpu\fg.ps1',
      '-Name', $Workload, '-TimeoutSec', "$TimeoutSec" -WindowStyle Hidden -PassThru
Start-Sleep $Mid
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
$b = [Windows.Forms.Screen]::PrimaryScreen.Bounds; $bmp = New-Object Drawing.Bitmap $b.Width, $b.Height
[Drawing.Graphics]::FromImage($bmp).CopyFromScreen(0, 0, 0, 0, $bmp.Size)
New-Item -ItemType Directory -Force C:\vgpu\bench | Out-Null; $bmp.Save("C:\vgpu\bench\$Tag-mid.png"); $bmp.Dispose()
while (-not (Get-ChildItem $dir -Filter '*.3dmark-result' | ? LastWriteTime -gt $t0) -and ((Get-Date) - $t0).TotalSeconds -lt $TimeoutSec) { Start-Sleep 3 }
Stop-Process -Id $fg.Id -Force -EA 0
Get-ChildItem $dir -Filter '*.3dmark-result' | ? LastWriteTime -gt $t0 | % { "RESULT $($_.Name)" }
Get-Content "$dir\3DMark.log" -Tail 400 | Select-String -Pattern 'score|fps|focus lost|BenchmarkRunError|DEVICE_REMOVED' | Select -Last 8 | % { "   " + $_.Line.Substring(0, [math]::Min(200, $_.Line.Length)) }
