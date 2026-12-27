# Launch AgentRail (IntelligentTerminal 0.8.0.20) packaged app + verify process by path
$ErrorActionPreference = 'Continue'
$m = Get-AppxPackageManifest (Get-AppxPackage -Name "IntelligentTerminal")
$appid = $m.Package.Applications.Application.Id | Select-Object -First 1
Write-Output "APPID=$appid"
explorer.exe "shell:AppsFolder\IntelligentTerminal_8wekyb3d8bbwe!$appid"
Start-Sleep -Seconds 8
$procs = Get-Process -Name "WindowsTerminal" -ErrorAction SilentlyContinue | Where-Object { $_.Path -like "*IntelligentTerminal_0.8*" }
if ($procs) {
    Write-Output "SMOKE_OK pid=$($procs.Id -join ',')"
    Write-Output "PATH=$($procs[0].Path)"
} else {
    Write-Output "SMOKE_FAIL"
    Get-Process -Name "WindowsTerminal" -ErrorAction SilentlyContinue | ForEach-Object { Write-Output "OTHER: $($_.Path)" }
}
