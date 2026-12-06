# Install a staged vgpu3d package zip (build/package_kmd3d.sh) over SSH and report the result:
# driver version, adapter status, boot guard, new DWM crash events and minidumps.
param([string]$Zip = "C:\vgpu\vgpu3d-m1.zip")
$start = Get-Date
if (-not (Get-Process Dbgview64 -EA 0)) { Start-ScheduledTask vgpu-dbgview; Start-Sleep 3 }
Remove-Item -Recurse -Force C:\vgpu\m1 -EA 0
Expand-Archive $Zip C:\vgpu\m1
Push-Location C:\vgpu\m1\vgpu3d
powershell -NoProfile -ExecutionPolicy Bypass -File .\install.ps1 2>&1 | Select-String "installed on|ERROR|reboot|Fail"
Pop-Location
Start-Sleep 10
Get-PnpDevice -Class Display | % { "adapter: $($_.FriendlyName) $($_.Status) $($_.Problem)" }
"driver: " + (Get-CimInstance Win32_VideoController | ? Name -match vgpu).DriverVersion
"VgpuBootGuard: " + (Get-ItemProperty HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D -EA 0).VgpuBootGuard
$dwm = Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=$start} -EA 0 | ? { $_.Message -match 'dwm' -and $_.LevelDisplayName -eq 'Error' }
"DWM errors since install: $(@($dwm).Count)"
$dwm | Select -First 3 | % { "  " + ($_.Message -split "`n")[0..3] -join ' | ' }
Get-ChildItem C:\Windows\Minidump -EA 0 | ? LastWriteTime -gt $start | % { "minidump: $($_.Name)" }
