# AgentRail baseline build (Task 2) — runs the documented PowerShell flow
Start-Transcript -Path C:\Users\zhouchi\.codes\agentrail\baseline-build.log -Force
Set-Location C:\Users\zhouchi\.codes\agentrail
Import-Module .\tools\OpenConsole.psm1
Set-MsBuildDevEnvironment
Invoke-OpenConsoleBuild
Write-Output "BUILD_DONE LASTEXITCODE=$LASTEXITCODE"
Stop-Transcript
