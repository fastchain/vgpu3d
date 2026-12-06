# Runs C:\vgpu\job.ps1 in the interactive session (via scheduled task vgpu-run); output -> C:\vgpu\job.txt
& C:\vgpu\job.ps1 *> C:\vgpu\job.txt
"--- done $(Get-Date -f s)" | Add-Content C:\vgpu\job.txt
