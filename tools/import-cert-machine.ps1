# Import AgentRail dev cert into LocalMachine\Root (elevated, UAC prompt)
$cer = Join-Path $env:TEMP "agentrail-debug-cert.cer"
Export-Certificate -Cert (Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Thumbprint -eq "9CE342295552802CEDFC1DA305C95E04D1C7BEDC" }) -FilePath $cer | Out-Null
$inner = "Import-Certificate -FilePath '$cer' -CertStoreLocation Cert:\LocalMachine\Root | Out-Null; Write-Output DONE"
$p = Start-Process -FilePath "pwsh.exe" -ArgumentList @('-NoProfile','-Command',$inner) -Verb RunAs -Wait -PassThru
Write-Output "ELEVATE_EXIT=$($p.ExitCode)"
