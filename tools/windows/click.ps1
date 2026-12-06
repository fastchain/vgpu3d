param([int]$X, [int]$Y, [int]$Wait = 4, [string]$Shot = 'dmc')
Add-Type -TypeDefinition @"
using System; using System.Runtime.InteropServices;
public static class M { [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, IntPtr e); }
"@
[void][M]::SetProcessDPIAware()
if ($X -ge 0) { [void][M]::SetCursorPos($X, $Y); Start-Sleep -Milliseconds 300
  [M]::mouse_event(2, 0, 0, 0, [IntPtr]::Zero); Start-Sleep -Milliseconds 80; [M]::mouse_event(4, 0, 0, 0, [IntPtr]::Zero) }
Start-Sleep $Wait
& C:\vgpu\shot.ps1 | Out-Null; Copy-Item C:\vgpu\m2test\fusion.png "C:\vgpu\m2test\$Shot.png" -Force
