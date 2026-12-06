param([switch]$NoInstall)
if (-not $NoInstall) {
  Get-Process 3DMark* -EA 0 | Stop-Process -Force
  $p = Start-Process C:\vgpu\vgpu3d-setup-1.0.26312.exe -ArgumentList '/S' -Wait -PassThru; "setup exit=$($p.ExitCode)"; Start-Sleep 10
}
Get-Process 3DMark* -EA 0 | Stop-Process -Force
Get-CimInstance Win32_Process | ? { $_.ExecutablePath -match '3DMark' } | % { Stop-Process -Id $_.ProcessId -Force -EA 0 }; Start-Sleep 8
$log = "$env:USERPROFILE\Documents\3DMark\3DMark.log"; $n0 = (Get-Content $log -EA 0).Count
Start-Process 'steam://rungameid/231350'
$t0 = Get-Date; while (((Get-Date) - $t0).TotalSeconds -lt 180) { Start-Sleep 3; if ((Get-Content $log -EA 0 | select -Skip $n0) -match 'got Steam language') { break } }
Start-Sleep 20
& C:\vgpu\click.ps1 -X 516 -Y 590 -Wait 1 -Shot snr-0
Start-Sleep 50; & C:\vgpu\shot.ps1 | Out-Null; Copy-Item C:\vgpu\m2test\fusion.png C:\vgpu\m2test\snr-m1.png -Force
Start-Sleep 25; & C:\vgpu\shot.ps1 | Out-Null; Copy-Item C:\vgpu\m2test\fusion.png C:\vgpu\m2test\snr-m2.png -Force
$t0 = Get-Date; while (((Get-Date) - $t0).TotalSeconds -lt 240) { Start-Sleep 5; $c = Get-Content $log -EA 0; if (($c | select -Skip $n0) -match 'Benchmark completed|BenchmarkRunError|Wrote result') { break } }
Start-Sleep 5
& C:\vgpu\shot.ps1 | Out-Null; Copy-Item C:\vgpu\m2test\fusion.png C:\vgpu\m2test\snr-1.png -Force
Get-Content $log | select -Skip $n0 | ? { $_ -notmatch 'authentication ticket' } | Set-Content C:\vgpu\snlog.txt
"log lines: $((Get-Content C:\vgpu\snlog.txt).Count)"
"--- done"
