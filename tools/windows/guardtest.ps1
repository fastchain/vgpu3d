# Boot-guard check: arm with -Arm, then reboot.  At the next boot the startup task (SYSTEM) logs the guard and
# restarts the VM cleanly within seconds, while the guard is still set; at the boot after that the driver must load.
# Results: C:\vgpu\guardtest.log.  Run with -Report after the second boot.
param([switch]$Arm, [switch]$Report)
$log = 'C:\vgpu\guardtest.log'; $svc = 'HKLM:\SYSTEM\CurrentControlSet\Services\VioGpu3D'
if ($Arm) {
  Set-Content C:\vgpu\guardtest.flag (Get-Date -f s)
  $a = New-ScheduledTaskAction -Execute powershell.exe -Argument '-NoProfile -ExecutionPolicy Bypass -File C:\vgpu\guardtest.ps1'
  Register-ScheduledTask vgpu-guardtest -Action $a -Trigger (New-ScheduledTaskTrigger -AtStartup) -User SYSTEM -RunLevel Highest -Force | Out-Null
  "armed: reboot now"; return
}
if ($Report) {
  Get-Content $log -EA 0
  Get-PnpDevice -Class Display | % { "now: $($_.FriendlyName) $($_.Status) $($_.Problem)" }
  "now: VgpuBootGuard=$((Get-ItemProperty $svc -EA 0).VgpuBootGuard)"
  Unregister-ScheduledTask vgpu-guardtest -Confirm:$false -EA 0; return
}
# startup task
$boot = (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
$up = [math]::Round(((Get-Date) - $boot).TotalSeconds)
$dev = Get-PnpDevice -Class Display | Select -First 1
"$(Get-Date -f s) boot uptime=${up}s adapter=$($dev.Status)/$($dev.Problem) VgpuBootGuard=$((Get-ItemProperty $svc -EA 0).VgpuBootGuard)" | Add-Content $log
if (Test-Path C:\vgpu\guardtest.flag) {
  Remove-Item C:\vgpu\guardtest.flag
  "$(Get-Date -f s) clean restart at uptime ${up}s" | Add-Content $log
  shutdown /r /t 0 /c "vgpu boot guard test"
}
