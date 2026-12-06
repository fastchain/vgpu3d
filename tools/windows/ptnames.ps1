Get-Process PerformanceTest64 -EA 0 | Stop-Process -Force
$b = [IO.File]::ReadAllBytes("C:\bench\PerformanceTest\PerformanceTest64.exe")
$u = [Text.Encoding]::Unicode.GetString($b); $a = [Text.Encoding]::ASCII.GetString($b)
(([regex]::Matches($u, "G3D_[A-Z0-9_]+") + [regex]::Matches($a, "G3D_[A-Z0-9_]+")) | % Value | sort -Unique) -join ' '
