# Install a vgpu3d-setup-<version>.exe silently (/S) over SSH and report the result:
# exit code, driver version, adapter status, boot guard, new DWM errors and minidumps.
param([Parameter(Mandatory)][string]$Setup)
$start = Get-Date
$p = Start-Process $Setup -ArgumentList '/S' -Wait -PassThru
"setup exit: $($p.ExitCode)"
Start-Sleep 10
Get-PnpDevice -Class Display | % { "adapter: $($_.FriendlyName) $($_.Status) $($_.Problem)" }
"driver: " + (Get-CimInstance Win32_VideoController | ? Name -match vgpu).DriverVersion
"VgpuBootGuard: " + (Get-ItemProperty HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D -EA 0).VgpuBootGuard
$dwm = Get-WinEvent -FilterHashtable @{LogName='Application'; StartTime=$start} -EA 0 | ? { $_.Message -match 'dwm' -and $_.LevelDisplayName -eq 'Error' }
"DWM errors since install: $(@($dwm).Count)"
Get-ChildItem C:\Windows\Minidump -EA 0 | ? LastWriteTime -gt $start | % { "minidump: $($_.Name)" }
