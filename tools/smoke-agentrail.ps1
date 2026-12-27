# Deploy signed bundle + smoke launch
$ErrorActionPreference = 'Stop'
$bundle = "C:\Users\zhouchi\.codes\agentrail\src\cascadia\CascadiaPackage\AppPackages\CascadiaPackage_0.8.0.20_Debug_Test\CascadiaPackage_0.8.0.20_x64_Debug.msixbundle"
$s = Get-AuthenticodeSignature $bundle
Write-Output "STATUS=$($s.Status)"
Write-Output "SIGNER=$($s.SignerCertificate.Subject)"
try {
    Add-AppxPackage -Path $bundle -ErrorAction Stop
    Write-Output "DEPLOY_OK"
} catch {
    Write-Output "DEPLOY_FAIL: $($_.Exception.Message)"
    exit 2
}
$pkg = Get-AppxPackage | Where-Object { $_.Name -like "*Cascadia*" } | Select-Object -First 1
Write-Output "PKG=$($pkg.PackageFamilyName)"
$appid = (Get-AppxPackageManifest $pkg).Package.Applications.Application.Id | Select-Object -First 1
$full = "$($pkg.PackageFamilyName)!$appid"
Write-Output "AUMID=$full"
explorer.exe "shell:AppsFolder\$full"
Start-Sleep -Seconds 6
$proc = Get-Process -Name "WindowsTerminal" -ErrorAction SilentlyContinue
if ($proc) { Write-Output "SMOKE_OK pid=$($proc.Id -join ',')" } else { Write-Output "SMOKE_FAIL" }
