<#
.SYNOPSIS
Stages the official Windows x64 CPython runtime in a Windows release tree.
.EXAMPLE
pwsh -File ./install-win-python.ps1 -RuntimeRoot ./staging/runtime
#>
[CmdletBinding()]
param(
    [string]$RuntimeRoot = "",
    [switch]$Standalone
)

$ErrorActionPreference = 'Stop'
$version = '3.13.15'
$url = "https://www.python.org/ftp/python/$version/python-$version-embed-amd64.zip"
$sha256 = 'D1F04D990AEE1253D8569E8E5104E30FA9F5FA830899F14843448872D936A2CF'
if (-not $RuntimeRoot) { $RuntimeRoot = Join-Path $PSScriptRoot 'win-runtime' }
$parent = $RuntimeRoot
if (-not $Standalone) {
    $parent = Join-Path $RuntimeRoot 'preparer'
    if (-not (Test-Path -LiteralPath (Join-Path $parent 'run.py') -PathType Leaf)) {
        throw "Expected the staged Windows package at $parent (missing run.py)."
    }
}
$destination = Join-Path $parent 'python'
if (Test-Path -LiteralPath $destination) {
    throw "Destination already exists: $destination"
}
$temp = Join-Path ([IO.Path]::GetTempPath()) ("n3-python-" + [guid]::NewGuid())
New-Item -ItemType Directory -Path $temp | Out-Null
try {
    $zip = Join-Path $temp 'python.zip'
    $unpacked = Join-Path $temp 'python'
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $zip
    if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $sha256) {
        throw "SHA-256 mismatch for $url"
    }
    Expand-Archive -LiteralPath $zip -DestinationPath $unpacked
    $exe = Join-Path $unpacked 'python.exe'
    $signature = Get-AuthenticodeSignature -LiteralPath $exe
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.GetNameInfo('SimpleName', $false) -ne 'Python Software Foundation') {
        throw "Unexpected Authenticode signature for python.exe: $($signature.Status)"
    }
    if (-not (Test-Path -LiteralPath (Join-Path $unpacked 'LICENSE.txt') -PathType Leaf)) {
        throw 'The official license is missing.'
    }
    # The archived stdlib and DLLs live here. The preparer imports tools from
    # the parent directory, including when Windows starts multiprocessing workers.
    Set-Content -LiteralPath (Join-Path $unpacked 'python313._pth') -Encoding Ascii -Value @('python313.zip', '.', '..')
    New-Item -ItemType Directory -Path $parent -Force | Out-Null
    Move-Item -LiteralPath $unpacked -Destination $destination
    Write-Output "CPython $version x64 staged at $destination (SHA-256 $sha256)"
} finally {
    $resolved = (Resolve-Path -LiteralPath $temp).ProviderPath
    if ($resolved -eq $temp -and (Split-Path -Leaf $resolved) -match '^n3-python-[0-9a-f-]{36}$') {
        Remove-Item -LiteralPath $resolved -Recurse -Force
    }
}
