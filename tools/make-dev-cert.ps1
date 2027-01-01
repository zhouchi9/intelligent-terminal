# Create AgentRail dev signing cert matching AppxManifest publisher + export TemporaryKey.pfx + trust it
# Pure .NET implementation: this host's Microsoft.PowerShell.Security module is broken,
# so the Cert: PSDrive, New-SelfSignedCertificate, Export-PfxCertificate and
# Import-Certificate cmdlets are all unavailable here.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Security

$subj = 'CN=AgentRail Dev'
$friendly = 'AgentRail Debug'

$myStore = [System.Security.Cryptography.X509Certificates.X509Store]::new('My', 'CurrentUser')
$myStore.Open('ReadWrite')
$existing = $myStore.Certificates |
    Where-Object { $_.Subject -eq $subj -and $_.FriendlyName -eq $friendly } |
    Select-Object -First 1

if ($existing) {
    $cert = $existing
    Write-Output "CERT_EXISTS $($cert.Thumbprint)"
} else {
    # RSACryptoServiceProvider persisted in a signature key container:
    # Appx signing (signtool) rejects PFX whose private key lacks KeySpec=AT_SIGNATURE,
    # which is what a plain RSA.Create() ephemeral key produces.
    $csp = [System.Security.Cryptography.CspParameters]::new()
    $csp.KeyContainerName = 'agentrail-dev-signing'
    $csp.KeyNumber = [System.Security.Cryptography.KeyNumber]::Signature
    $rsa = [System.Security.Cryptography.RSACryptoServiceProvider]::new(2048, $csp)
    $req = [System.Security.Cryptography.X509Certificates.CertificateRequest]::new(
        $subj, $rsa,
        [System.Security.Cryptography.HashAlgorithmName]::SHA256,
        [System.Security.Cryptography.RSASignaturePadding]::Pkcs1)
    # Code-signing EKU
    $ekuOids = [System.Security.Cryptography.OidCollection]::new()
    $ekuOids.Add([System.Security.Cryptography.Oid]::new('1.3.6.1.5.5.7.3.3')) | Out-Null
    $req.CertificateExtensions.Add(
        [System.Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension]::new($ekuOids, $false))
    # Not a CA
    $req.CertificateExtensions.Add(
        [System.Security.Cryptography.X509Certificates.X509BasicConstraintsExtension]::new($false, $false, 0, $false))
    $cert = $req.CreateSelfSigned([DateTimeOffset]::UtcNow.AddDays(-1), [DateTimeOffset]::UtcNow.AddYears(3))
    $cert.FriendlyName = $friendly
    $myStore.Add($cert)
    Write-Output "CERT_CREATED $($cert.Thumbprint)"
}
$myStore.Close()

# Export PFX (empty password) straight into the package signing key location.
$pfx = 'C:\Users\zhouchi\.codes\agentrail\src\cascadia\CascadiaPackage\CascadiaPackage_TemporaryKey.pfx'
$pfxBytes = $cert.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Pfx)
[System.IO.File]::WriteAllBytes($pfx, $pfxBytes)
Write-Output 'PFX_OK'

# Trust the cert for package registration (CurrentUser Root).
$rootStore = [System.Security.Cryptography.X509Certificates.X509Store]::new('Root', 'CurrentUser')
$rootStore.Open('ReadWrite')
$alreadyTrusted = $rootStore.Certificates | Where-Object { $_.Thumbprint -eq $cert.Thumbprint } | Select-Object -First 1
if ($alreadyTrusted) {
    Write-Output 'ROOT_ALREADY_TRUSTED'
} else {
    $rootStore.Add($cert)
    Write-Output 'ROOT_IMPORT_OK'
}
$rootStore.Close()
