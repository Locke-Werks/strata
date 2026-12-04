# Packs the sparse identity package Strata.Sparse.msix: manifest and logos
# only, no binaries. Sign the output with the same certificate whose subject is
# the manifest Publisher, then ship it next to StrataGui.exe.
[CmdletBinding()]
param(
    # Four-part, as MSIX requires.
    [Parameter(Mandatory)][string]$Version,
    [string]$Publisher = $env:STRATA_MSIX_PUBLISHER,
    [string]$OutDir = (Join-Path $PSScriptRoot 'out'),
    [string]$MakeAppx
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (-not $Publisher) {
    $Publisher = 'CN="Specter Point Intelligence, LLC", O="Specter Point Intelligence, LLC", L=Colorado Springs, S=Colorado, C=US, PostalCode=80923'
}
if ($Version -notmatch '^\d+\.\d+\.\d+\.\d+$') {
    throw "Version must be four numeric parts, got '$Version'"
}

if (-not $MakeAppx) {
    $cmd = Get-Command makeappx.exe -ErrorAction SilentlyContinue
    if ($cmd) {
        $MakeAppx = $cmd.Source
    } else {
        $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
        $MakeAppx = Get-ChildItem $kits -Directory -Filter '10.*' -ErrorAction SilentlyContinue |
            Sort-Object { [version]$_.Name } -Descending |
            ForEach-Object { Join-Path $_.FullName 'x64\makeappx.exe' } |
            Where-Object { Test-Path $_ } |
            Select-Object -First 1
    }
    if (-not $MakeAppx) { throw 'makeappx.exe not found; install the Windows SDK' }
}

$stage = Join-Path ([IO.Path]::GetTempPath()) ("strata-sparse-" + [guid]::NewGuid())
New-Item -ItemType Directory -Force -Path $stage | Out-Null
try {
    Copy-Item (Join-Path $PSScriptRoot 'Assets') -Destination $stage -Recurse

    $escaped = [Security.SecurityElement]::Escape($Publisher)
    $manifest = Get-Content (Join-Path $PSScriptRoot 'AppxManifest.xml') -Raw
    $manifest = $manifest.Replace('@STRATA_MSIX_PUBLISHER@', $escaped).Replace('@STRATA_VERSION@', $Version)
    [IO.File]::WriteAllText((Join-Path $stage 'AppxManifest.xml'), $manifest, [Text.UTF8Encoding]::new($false))

    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $out = Join-Path $OutDir 'Strata.Sparse.msix'
    # /nv: the manifest names StrataGui.exe and StrataShell.dll, which are not
    # in a sparse package by design, so content validation has to be skipped.
    & $MakeAppx pack /d $stage /p $out /nv /o
    if ($LASTEXITCODE -ne 0) { throw "makeappx failed with $LASTEXITCODE" }
    $out
} finally {
    Remove-Item -Recurse -Force $stage -ErrorAction SilentlyContinue
}
