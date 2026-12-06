# List display modes, or set one: setmode.ps1 [-W 1920 -H 1080]
param([int]$W = 0, [int]$H = 0)
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public class DM2 {
  [DllImport("user32.dll")] static extern bool EnumDisplaySettingsW(IntPtr dev, int n, byte[] dm);
  [DllImport("user32.dll")] static extern int ChangeDisplaySettingsW(byte[] dm, int flags);
  static byte[] New() { byte[] b = new byte[220 + 64]; BitConverter.GetBytes((short)220).CopyTo(b, 68); return b; }
  static string S(byte[] b) { return BitConverter.ToInt32(b, 172) + "x" + BitConverter.ToInt32(b, 176) + "@" + BitConverter.ToInt32(b, 184); }
  public static string Current() { byte[] b = New(); return EnumDisplaySettingsW(IntPtr.Zero, -1, b) ? S(b) : "fail"; }
  public static string List() { StringBuilder s = new StringBuilder(); string last = "";
    for (int i = 0; ; i++) { byte[] b = New(); if (!EnumDisplaySettingsW(IntPtr.Zero, i, b)) break; string m = S(b); if (m != last) s.Append(m + " "); last = m; } return s.ToString(); }
  public static int Set(int w, int h) {
    for (int i = 0; ; i++) { byte[] b = New(); if (!EnumDisplaySettingsW(IntPtr.Zero, i, b)) return -99;
      if (BitConverter.ToInt32(b, 172) == w && BitConverter.ToInt32(b, 176) == h && BitConverter.ToInt32(b, 168) == 32) return ChangeDisplaySettingsW(b, 1); } }
}
"@
"current: " + [DM2]::Current(); "modes: " + [DM2]::List()
if ($W) { "ChangeDisplaySettings -> " + [DM2]::Set($W, $H); Start-Sleep 4; "now: " + [DM2]::Current() }
