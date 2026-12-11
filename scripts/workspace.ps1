#requires -Version 7.0
[CmdletBinding()]
param(
    [ValidateSet('Build', 'Test', 'Format', 'Check', 'Bench', 'Pack')]
    [string]$Action = 'Build',

    [switch]$NoNativePch
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'WorkspacePaths.ps1')
$source = Split-Path $PSScriptRoot -Parent
$local = Get-LeviSkullLocalRoot

function Invoke-Xmake {
    & xmake @args
    if ($LASTEXITCODE -ne 0) { throw "xmake exited with code $LASTEXITCODE." }
}

function Invoke-Format([switch]$CheckOnly) {
    [string[]]$options = if ($CheckOnly) { '--dry-run', '--Werror' } else { '-i' }
    $files = Get-ChildItem -LiteralPath @((Join-Path $source 'src'), (Join-Path $source 'test')) -File -Recurse |
        Where-Object { $_.Extension -in '.cpp', '.h' } | Sort-Object FullName
    $clangArgs = $options + @($files.FullName)
    & clang-format @clangArgs
    if ($LASTEXITCODE -ne 0) { throw "clang-format exited with code $LASTEXITCODE." }
}

$previousConfig = $env:XMAKE_CONFIGDIR
$previousWorkspace = $env:LEVISKULL_WORKSPACE
$previousPath = $env:Path
Push-Location -LiteralPath $source
try {
    $llvm = Join-Path ${env:ProgramFiles} 'LLVM/bin'
    if ((Test-Path -LiteralPath $llvm -PathType Container) -and !(Get-Command clang-format -ErrorAction SilentlyContinue)) {
        $env:Path = "$llvm;$env:Path"
    }

    if ($Action -in 'Format', 'Check') {
        Invoke-Format -CheckOnly:($Action -eq 'Check')
        if ($Action -eq 'Format') { return }
    }

    New-Item -ItemType Directory -Path $local -Force | Out-Null
    $env:XMAKE_CONFIGDIR = $local
    $env:LEVISKULL_WORKSPACE = $local
    $pch = if ($NoNativePch) { 'n' } else { 'y' }
    Invoke-Xmake f -y -p windows -a x64 -m release -o (Join-Path $local 'build') "--native_pch=$pch" `
        "--ccachedir=$(Join-Path $local 'cache')"

    switch ($Action) {
        'Build' { Invoke-Xmake -y LeviSkull }
        { $_ -in 'Test', 'Check' } { Invoke-Xmake test -y }
        'Bench' {
            Invoke-Xmake -y LeviSkull-bench
            Invoke-Xmake run LeviSkull-bench
        }
        'Pack' {
            Invoke-Xmake -y LeviSkull
            & (Join-Path $PSScriptRoot 'build-head-mask.ps1')
            & (Join-Path $PSScriptRoot 'build-release.ps1')
        }
    }
} finally {
    $env:XMAKE_CONFIGDIR = $previousConfig
    $env:LEVISKULL_WORKSPACE = $previousWorkspace
    $env:Path = $previousPath
    Pop-Location
}
