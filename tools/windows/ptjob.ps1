Remove-Item C:\vgpu\pt-gc.txt -EA 0
$p = Start-Process C:\bench\PerformanceTest\PerformanceTest64.exe -ArgumentList "/s","C:\vgpu\ptgc.ptscript" -WorkingDirectory C:\bench\PerformanceTest -PassThru
Start-Sleep 45
& C:\vgpu\shot.ps1 | Out-Null; Copy-Item C:\vgpu\m2test\fusion.png C:\vgpu\m2test\pt-gc.png -Force
if (-not $p.WaitForExit(600000)) { "TIMEOUT"; Stop-Process -Id $p.Id -Force }
Get-Content C:\vgpu\pt-gc.txt -EA 0 | Select-String -Pattern 'Compute|GPU|OpenCL|Mandel|Bitonic|Particle|QJulia|Physics|Score|Mark' | % Line
"--- done"
