# The publish tool against GTG's own reader: what tools/update/publish-update.ps1
# writes must be what src/update accepts, signed and unsigned, a source changed
# after publishing must be refused, and a build that is not whole or not of one
# version must leave the source as it was. The payload is a pair of test
# binaries standing in for GpuThermalGuard.exe and gtg_overlay.dll, given the
# version each publish is of; the certificates are made in memory and never put
# in any store.
param(
    [Parameter(Mandatory = $true)][string]$Tests,
    [Parameter(Mandatory = $true)][string]$Exe,
    [Parameter(Mandatory = $true)][string]$Dll
)
$ErrorActionPreference = 'Stop'
$publish = Join-Path $PSScriptRoot '..\..\tools\update\publish-update.ps1'

Add-Type -TypeDefinition @"
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
public static class GtgVersionStamp {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr BeginUpdateResourceW(string file, bool deleteExisting);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool UpdateResourceW(IntPtr update, IntPtr type, IntPtr name, ushort language,
                                       byte[] data, uint size);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool EndUpdateResourceW(IntPtr update, bool discard);

    // VS_VERSIONINFO with its fixed part alone.
    public static void Set(string file, uint major, uint minor, uint patch) {
        var data = new MemoryStream();
        var to = new BinaryWriter(data);
        to.Write((ushort)92);
        to.Write((ushort)52);
        to.Write((ushort)0);
        to.Write(Encoding.Unicode.GetBytes("VS_VERSION_INFO\0"));
        to.Write((ushort)0);
        uint high = (major << 16) | minor, low = patch << 16;
        foreach (uint part in new uint[] { 0xFEEF04BD, 0x10000, high, low, high, low, 0x3F, 0,
                                           0x40004, 1, 0, 0, 0 }) {
            to.Write(part);
        }
        var update = BeginUpdateResourceW(file, false);
        if (update == IntPtr.Zero ||
            !UpdateResourceW(update, (IntPtr)16, (IntPtr)1, 0, data.ToArray(), (uint)data.Length) ||
            !EndUpdateResourceW(update, false)) {
            throw new Win32Exception(Marshal.GetLastWin32Error());
        }
    }
}
"@

function New-Signer([string]$subject) {
    $rsa = [Security.Cryptography.RSA]::Create(3072)
    $request = New-Object Security.Cryptography.X509Certificates.CertificateRequest($subject, $rsa,
        [Security.Cryptography.HashAlgorithmName]::SHA256, [Security.Cryptography.RSASignaturePadding]::Pkcs1)
    $usage = New-Object Security.Cryptography.OidCollection
    [void]$usage.Add((New-Object Security.Cryptography.Oid '1.3.6.1.5.5.7.3.3'))
    $request.CertificateExtensions.Add(
        (New-Object Security.Cryptography.X509Certificates.X509EnhancedKeyUsageExtension($usage, $false)))
    $made = $request.CreateSelfSigned([DateTimeOffset]::UtcNow.AddDays(-1), [DateTimeOffset]::UtcNow.AddDays(1))
    $password = [Guid]::NewGuid().ToString()
    $flags = [Security.Cryptography.X509Certificates.X509KeyStorageFlags]::EphemeralKeySet
    return [Security.Cryptography.X509Certificates.X509Certificate2]::new($made.Export('Pfx', $password), $password, $flags)
}

function Get-Pin($certificate) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($certificate.RawData)).Replace('-', '') }
    finally { $sha.Dispose() }
}

$work = Join-Path ([IO.Path]::GetTempPath()) "gtg-update-publish-$PID"
$build = Join-Path $work 'build'
$source = Join-Path $work 'source'
New-Item -ItemType Directory -Path $build, $source -Force | Out-Null
$failed = 0
function Expect([string]$what, [bool]$ok, [string]$detail) {
    if (-not $ok) { $script:failed++ }
    '{0} {1}  {2}' -f $(if ($ok) { 'ok  ' } else { 'FAIL' }), $what, $detail
}

# A file of the build, of a version. A mark makes builds of one version differ.
$payload = @{
    'GpuThermalGuard.exe' = [IO.File]::ReadAllBytes($Exe)
    'gtg_overlay.dll' = [IO.File]::ReadAllBytes($Dll)
    'gtg-mcp.exe' = [IO.File]::ReadAllBytes($Exe)
}
function Set-BuildFile([string]$name, [string]$version, [byte[]]$mark = @()) {
    $file = Join-Path $build $name
    [IO.File]::WriteAllBytes($file, $payload[$name])
    $parts = $version -split '\.'
    # A scanner may still hold the file just written.
    for ($attempt = 0; ; $attempt++) {
        try { [GtgVersionStamp]::Set($file, $parts[0], $parts[1], $parts[2]); break }
        catch { if ($attempt -ge 20) { throw }; Start-Sleep -Milliseconds 100 }
    }
    if ($mark.Count) { [IO.File]::WriteAllBytes($file, [byte[]]([IO.File]::ReadAllBytes($file) + $mark)) }
}
function Set-Build([string]$version, [byte[]]$mark = @()) {
    foreach ($name in @(Get-ChildItem -LiteralPath $build -File | ForEach-Object Name) + 'GpuThermalGuard.exe', 'gtg_overlay.dll' | Sort-Object -Unique) {
        Set-BuildFile $name $version $mark
    }
}

# Everything on the source, to see that nothing of it changed.
function Get-SourceState {
    (@(Get-ChildItem -LiteralPath $source -File -Recurse | Sort-Object FullName | ForEach-Object {
        $sha = [Security.Cryptography.SHA256]::Create()
        $_.FullName + '=' + [BitConverter]::ToString($sha.ComputeHash([IO.File]::ReadAllBytes($_.FullName)))
    }) -join "`n")
}

# A publish that must not happen, and why it says so.
function Expect-Refused([string]$what, [string]$why, [hashtable]$options) {
    $before = Get-SourceState
    $said = ''
    try { & $publish -Source $source -Build $build -Unsigned -AllowLocal @options | Out-Null } catch { $said = "$_" }
    Expect "refused: $what" ($said -match $why) $said
    Expect '  and the source is as it was' ($before -eq (Get-SourceState)) ''
}
try {
    Set-Build '1.2.3'

    $plain = & $publish -Source $source -Build $build -Version '1.2.3' -Unsigned -AllowLocal -Notes 'first'
    $answer = (& $Tests check-source $source overlay | Out-String).Trim()
    Expect 'unsigned release accepted' ($LASTEXITCODE -eq 0 -and $answer -match '^ok version=1\.2\.3 .*files=2 unsigned') $answer
    $answer = (& $Tests check-source $source no-overlay | Out-String).Trim()
    Expect 'no-overlay is the executable alone' ($LASTEXITCODE -eq 0 -and $answer -match '^ok version=1\.2\.3 .*files=1 unsigned') $answer

    # A GitHub release's assets: flat, one manifest, both variants on one executable.
    $assets = Join-Path $work 'assets'
    $flat = & $publish -ReleaseAssets $assets -Build $build -Version '1.2.3' -Unsigned
    $names = @(Get-ChildItem -LiteralPath $assets -File | ForEach-Object Name | Sort-Object)
    Expect 'release assets are three files' ($names.Count -eq 3 -and -not (Compare-Object $names @('GpuThermalGuard.exe', 'gtg-update.json', 'gtg_overlay.dll'))) ($names -join ',')
    $read = [IO.File]::ReadAllText((Join-Path $assets 'gtg-update.json')) | ConvertFrom-Json
    Expect 'no folders, one build' ($read.variants.overlay.dir -eq '' -and $read.variants.'no-overlay'.dir -eq '' -and
        $read.variants.overlay.build -eq $read.variants.'no-overlay'.build) "$($read.variants.overlay.dir)|$($read.variants.'no-overlay'.dir)"
    $answer = (& $Tests check-source $assets overlay | Out-String).Trim()
    Expect 'release assets read as overlay' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.3 .*files=2') $answer
    $answer = (& $Tests check-source $assets no-overlay | Out-String).Trim()
    Expect 'release assets read as no-overlay' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.3 .*files=1') $answer
    Expect 'the same release as the source' ($flat.Release -eq $plain.Release) "$($flat.Release) $($plain.Release)"

    $a = New-Signer 'CN=GTG Publish Test A'
    $b = New-Signer 'CN=GTG Publish Test B'
    Set-Build '1.2.4'
    $signed = & $publish -Source $source -Build $build -Version '1.2.4' -Certificate $a -AllowLocal
    $answer = (& $Tests check-source $source overlay (Get-Pin $a) | Out-String).Trim()
    Expect 'signed release accepted under its pin' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.4 .*pinned') $answer
    $answer = (& $Tests check-source $source overlay (Get-Pin $b) | Out-String).Trim()
    Expect 'refused under another pin' ($LASTEXITCODE -ne 0 -and $answer -match 'other-signer') $answer
    Expect 'each release has its own folder' ($signed.Release -ne $plain.Release -and
        (Test-Path (Join-Path $source "builds\$($plain.Release)")) -and
        (Test-Path (Join-Path $source "builds\$($signed.Release)"))) "$($plain.Release) $($signed.Release)"

    $manifest = [IO.File]::ReadAllText((Join-Path $source 'gtg-update.json')) | ConvertFrom-Json
    $published = Join-Path $source (($manifest.variants.overlay.dir -replace '/', '\') + '\gtg_overlay.dll')
    $bytes = [IO.File]::ReadAllBytes($published)
    $bytes[100] = $bytes[100] -bxor 1
    [IO.File]::WriteAllBytes($published, $bytes)
    $answer = (& $Tests check-source $source overlay | Out-String).Trim()
    Expect 'a file changed after publishing is refused' ($LASTEXITCODE -ne 0 -and $answer -match 'SHA-256') $answer

    # The release names the bytes, not the version: two more builds that differ.
    Set-Build '1.2.5'
    & $publish -Source $source -Build $build -Version '1.2.5' -Unsigned -AllowLocal | Out-Null
    Set-Build '1.2.6' 6
    & $publish -Source $source -Build $build -Version '1.2.6' -Unsigned -AllowLocal -Notes 'again' | Out-Null
    $kept = @(Get-ChildItem -LiteralPath (Join-Path $source 'builds') -Directory).Count
    Expect 'the newest releases are kept, the rest removed' ($kept -le 3) "$kept folders"
    $answer = (& $Tests check-source $source overlay | Out-String).Trim()
    Expect 'the latest release is the one read' ($answer -match 'version=1\.2\.6') $answer

    # A build with the program agents start: signed, listed and in both variants.
    Set-Build '1.2.7'
    Set-BuildFile 'gtg-mcp.exe' '1.2.7'
    & $publish -Source $source -Build $build -Version '1.2.7' -Certificate $a -AllowLocal | Out-Null
    $answer = (& $Tests check-source $source overlay (Get-Pin $a) | Out-String).Trim()
    Expect 'three files with gtg-mcp.exe' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.7 .*files=3 pinned') $answer
    $answer = (& $Tests check-source $source no-overlay (Get-Pin $a) | Out-String).Trim()
    Expect 'and two without the overlay' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.7 .*files=2 pinned') $answer

    # The root is for installing by hand: always the newest, unless told not to.
    $rootVersion = {
        ('GpuThermalGuard.exe', 'gtg_overlay.dll', 'gtg-mcp.exe' | ForEach-Object {
            [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $source $_)).FileBuildPart }) -join ','
    }
    Expect 'the root has all three of it' ((& $rootVersion) -eq '7,7,7') (& $rootVersion)
    Set-Build '1.2.8'
    & $publish -Source $source -Build $build -Version '1.2.8' -Unsigned -AllowLocal -NoRoot | Out-Null
    Expect 'or is left alone' ((& $rootVersion) -eq '7,7,7') (& $rootVersion)

    # One version for all of it, and nothing that machines have may be missing.
    Set-Build '1.2.9'
    Set-BuildFile 'gtg-mcp.exe' '1.2.8'
    Expect-Refused 'a file of another version' 'gtg-mcp\.exe is version 1\.2\.8\.0, not 1\.2\.9\.0' @{ Version = '1.2.9' }
    [IO.File]::WriteAllBytes((Join-Path $build 'gtg-mcp.exe'), $payload['gtg-mcp.exe'])
    Expect-Refused 'a file without a version' 'gtg-mcp\.exe is version 0\.0\.0\.0' @{ Version = '1.2.9' }
    Remove-Item -LiteralPath (Join-Path $build 'gtg-mcp.exe')
    Expect-Refused 'a file that the source has is missing' 'has no gtg-mcp\.exe, which release 1\.2\.8 has' @{ Version = '1.2.9' }
    Set-BuildFile 'gtg-mcp.exe' '1.2.9'

    # Somebody runs GTG from the root.
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = Join-Path $source 'GpuThermalGuard.exe'
    $start.Arguments = "--game `"$(Join-Path $work 'nothing.dll')`" 60000"
    $start.UseShellExecute = $false
    $running = [Diagnostics.Process]::Start($start)
    try {
        Expect-Refused 'a file at the root in use' 'GpuThermalGuard\.exe at the root of the source is in use' @{ Version = '1.2.9' }
        & $publish -Source $source -Build $build -Version '1.2.9' -Unsigned -AllowLocal -NoRoot | Out-Null
        $answer = (& $Tests check-source $source overlay | Out-String).Trim()
        Expect 'without the root it is published' ($LASTEXITCODE -eq 0 -and $answer -match 'version=1\.2\.9 .*files=3') $answer
    } finally {
        if (-not $running.HasExited) { $running.Kill(); [void]$running.WaitForExit(5000) }
    }
    & $publish -Source $source -Build $build -Version '1.2.9' -Unsigned -AllowLocal | Out-Null
    Expect 'and once it is closed, the root too' ((& $rootVersion) -eq '9,9,9') (& $rootVersion)
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
"{0} failed" -f $failed
if ($failed) { exit 1 }
