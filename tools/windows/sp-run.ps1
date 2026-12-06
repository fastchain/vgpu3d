# Superposition benchmark run (engine arguments, windowed). usage: sp-run.ps1 -Api direct3d11|opengl
param([string]$Api = "direct3d11", [int]$W = 1920, [int]$H = 1080, [int]$Shaders = 2, [int]$Textures = 2)
$bin = "C:\bench\Superposition\bin"
$a = @("-preset","0","-video_app",$Api,"-shaders_quality","$Shaders","-textures_quality","$Textures","-dof","1","-motion_blur","1",
       "-video_vsync","0","-video_mode","-1","-console_command","`"world_load superposition/superposition && render_manager_create_textures 1`"",
       "-project_name","Superposition","-video_debug","0","-video_fullscreen","0","-video_width","$W","-video_height","$H",
       "-video_refresh","0","-sound_app","null","-data_path","../","-engine_config","../data/superposition/unigine.cfg",
       "-system_script","superposition/system_script.cpp","-extern_plugin","GPUMonitor","-mode","2")
$t0 = Get-Date
$p = Start-Process "$bin\superposition.exe" -ArgumentList $a -WorkingDirectory $bin -PassThru
Start-Sleep 75
& C:\vgpu\shot.ps1 | Out-Null
Copy-Item C:\vgpu\m2test\fusion.png "C:\vgpu\m2test\sp-$Api.png" -Force
if (-not $p.WaitForExit(1200000)) { "TIMEOUT"; $p.Kill() }
"exit $($p.ExitCode) $([math]::Round(((Get-Date) - $t0).TotalSeconds)) s"
Get-ChildItem "$env:USERPROFILE\Superposition" -Recurse -File -EA 0 | ? { $_.LastWriteTime -gt $t0 } | % { "--- $($_.FullName)"; Get-Content $_.FullName -Tail 15 }
