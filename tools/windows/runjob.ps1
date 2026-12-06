# Start C:\vgpu\job.ps1 in the interactive session (scheduled task vgpu-run, which runs run1.ps1),
# wait for "--- done" in C:\vgpu\job.txt and print it.  Used by tools/vgpu-job.sh.
param([int]$TimeoutSec = 300)
Remove-Item C:\vgpu\job.txt -EA 0
Stop-ScheduledTask vgpu-run -EA 0
Start-ScheduledTask vgpu-run
$t = 0
while (-not ((Test-Path C:\vgpu\job.txt) -and (Select-String -Path C:\vgpu\job.txt -Pattern "--- done" -Quiet)) -and $t -lt $TimeoutSec) { Start-Sleep 2; $t += 2 }
if ($t -ge $TimeoutSec) { "JOB TIMEOUT"; Stop-ScheduledTask vgpu-run -EA 0 }
Get-Content C:\vgpu\job.txt -EA 0
