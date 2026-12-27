# Create AgentRail dev signing cert matching AppxManifest publisher + export TemporaryKey.pfx + trust it
$ErrorActionPreference = 'Stop'
$subj = "CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US"
$existing = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $subj -and $_.FriendlyName -eq "AgentRail Debug" } | Select-Object -First 1
if ($existing) {
    $cert = $existing
    Write-Output "CERT_EXISTS $($cert.Thumbprint)"
} else {
    $cert = New-SelfSignedCertificate -Type Custom -Subject $subj -KeyUsage DigitalSignature `
        -FriendlyName "AgentRail Debug" -CertStoreLocation "Cert:\CurrentUser\My" `
        -NotAfter (Get-Date).AddYears(3) `
        -TextExtension @("2.5.29.37={text}1.3.6.1.5.5.7.3.3")
    Write-Output "CERT_CREATED $($cert.Thumbprint)"
}
$pfx = "C:\Users\zhouchi\.codes\agentrail\src\cascadia\CascadiaPackage\CascadiaPackage_TemporaryKey.pfx"
$password = ConvertTo-SecureString -String "" -AsPlainText -Force
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $password | Out-Null
Write-Output "PFX_OK"
$cer = Join-Path $env:TEMP "agentrail-debug-cert.cer"
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\CurrentUser\Root | Out-Null
Write-Output "ROOT_IMPORT_OK"
