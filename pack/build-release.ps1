[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$manifest = Join-Path $root 'bin/LeviSkull/manifest.json'
$dll = Join-Path $root 'bin/LeviSkull/LeviSkull.dll'
$pack = Join-Path $root 'dist/LeviSkullHeadMask.mcpack'
$metadata = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
$expected = Get-Content -LiteralPath (Join-Path $root 'manifest.json') -Raw | ConvertFrom-Json
if ($metadata.version -notmatch '^\d+\.\d+\.\d+$' -or $metadata.version -ne $expected.version -or
    $metadata.extraInfo.levilamina -ne $expected.extraInfo.levilamina -or
    $metadata.extraInfo.bedrockProtocol -ne $expected.extraInfo.bedrockProtocol) {
    throw 'Rebuild the current Release before packaging.'
}
$output = Join-Path $root "dist/LeviSkull-$($metadata.version)-windows-x64.zip"
$files = [ordered]@{
    'mods/LeviSkull/LeviSkull.dll' = $dll
    'mods/LeviSkull/manifest.json' = $manifest
    'README.md' = (Join-Path $root 'README.md')
    'LICENSE' = (Join-Path $root 'LICENSE')
    'tests/CLIENT_SMOKE.md' = (Join-Path $root 'tests/CLIENT_SMOKE.md')
}
if (Test-Path -LiteralPath $pack -PathType Leaf) {
    $config = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'head-mask.json') -Raw | ConvertFrom-Json
    $mask = [IO.Compression.ZipFile]::OpenRead($pack)
    try {
        $entry = $mask.GetEntry('manifest.json')
        if (!$entry) { throw 'Head Mask manifest is missing.' }
        $reader = [IO.StreamReader]::new($entry.Open())
        try { $packInfo = $reader.ReadToEnd() | ConvertFrom-Json } finally { $reader.Dispose() }
        if ($packInfo.header.uuid -ne $config.id -or ($packInfo.header.version -join '.') -ne $config.version) {
            throw 'Rebuild the current LeviSkull Head Mask before packaging.'
        }
    } finally { $mask.Dispose() }
    $files['optional/LeviSkullHeadMask.mcpack'] = $pack
}
foreach ($path in $files.Values) {
    if (!(Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing build input: $path" }
}

New-Item -ItemType Directory -Path (Split-Path $output -Parent) -Force | Out-Null
$temporary = "$output.new-$([guid]::NewGuid().ToString('N'))"
$archive = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
try {
    foreach ($file in $files.GetEnumerator()) {
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.Value, $file.Key) | Out-Null
    }
} finally { $archive.Dispose() }

$archive = [IO.Compression.ZipFile]::OpenRead($temporary)
try {
    if ($archive.Entries.Count -ne $files.Count) { throw 'Unexpected archive entry count.' }
    foreach ($file in $files.GetEnumerator()) {
        $entry = $archive.GetEntry($file.Key)
        if (!$entry) { throw "Missing archive entry: $($file.Key)" }
        $stream = $entry.Open()
        try {
            if ((Get-FileHash -InputStream $stream).Hash -ne (Get-FileHash -LiteralPath $file.Value).Hash) {
                throw "Archive entry differs from source: $($file.Key)"
            }
        } finally { $stream.Dispose() }
    }
} finally { $archive.Dispose() }

[IO.File]::Move($temporary, $output, $true)
$hash = (Get-FileHash -LiteralPath $output).Hash.ToLowerInvariant()
[IO.File]::WriteAllText("$temporary.sha256", "$hash  $([IO.Path]::GetFileName($output))`n")
[IO.File]::Move("$temporary.sha256", "$output.sha256", $true)
Get-FileHash -LiteralPath $output
