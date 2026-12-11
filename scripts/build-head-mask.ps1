#requires -Version 7.0
[CmdletBinding()]
param(
    [string]$OutputPath,
    [string]$SampleDirectory
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'WorkspacePaths.ps1')
$root = Split-Path $PSScriptRoot -Parent
$local = Get-LeviSkullLocalRoot
if (!$OutputPath) { $OutputPath = Join-Path $local 'dist/LeviSkullHeadMask.mcpack' }
if (!$SampleDirectory) { $SampleDirectory = Join-Path $local 'build/head-mask-inputs' }
$config = Get-Content -LiteralPath (Join-Path $root 'assets/head-mask.json') -Raw | ConvertFrom-Json -AsHashtable
$version = @($config.version.Split('.') | ForEach-Object { [int]$_ })
$placedCondition = "(query.mark_variant == $($config.placed_marker))"
$condition = "((query.mark_variant == $($config.marker)) || $placedCondition)"
$keep = 'head*','hat*','helmet*','hair*','face*','facial*','ear*','eye*','brow*','nose*','mouth*','jaw*','beard*','hood*','mask*'
$utf8 = [Text.UTF8Encoding]::new($false)
$source = "https://raw.githubusercontent.com/Mojang/bedrock-samples/$($config.sample_commit)/resource_pack"

function As-Molang($value) {
    if ($value -is [bool]) {
        if ($value) { return '1.0' }
        return '0.0'
    }
    return "($value)"
}

function Read-Sample([string]$path) {
    $name = [IO.Path]::GetFileName($path)
    $file = Join-Path $SampleDirectory $name
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) {
        New-Item -ItemType Directory -Path $SampleDirectory -Force | Out-Null
        $temp = "$file.new-$([guid]::NewGuid().ToString('N'))"
        Invoke-WebRequest -UseBasicParsing -Uri "$source/$path" -OutFile $temp
        if ((Get-FileHash -Algorithm SHA256 -LiteralPath $temp).Hash -ine $config.samples[$name]) {
            throw "Unexpected Mojang sample hash: $name"
        }
        [IO.File]::Move($temp,$file)
    }
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash -ine $config.samples[$name]) {
        throw "Unexpected Mojang sample hash: $name"
    }
    return Get-Content -LiteralPath $file -Raw | ConvertFrom-Json -AsHashtable
}

function Add-SkullMask($controller) {
    $wildcard = @($controller.part_visibility | Where-Object { $_.Contains('*') })
    if ($wildcard.Count -ne 1) { throw 'Expected exactly one stock visibility default.' }
    $originalDefault = As-Molang $wildcard[0]['*']
    $visibility = [Collections.Generic.List[object]]::new()
    $visibility.Add([ordered]@{'*' = "$originalDefault && !$condition"})
    foreach ($pattern in $keep) {
        $rule = [ordered]@{}
        $rule[$pattern] = $wildcard[0]['*']
        $visibility.Add($rule)
    }
    foreach ($rule in $controller.part_visibility) {
        foreach ($entry in $rule.GetEnumerator()) {
            if ($entry.Key -eq '*') { continue }
            $isHead = $false
            foreach ($pattern in $keep) {
                if ($entry.Key -like $pattern) { $isHead = $true; break }
            }
            $expression = As-Molang $entry.Value
            $override = [ordered]@{}
            $override[$entry.Key] = if ($isHead) { $entry.Value } else { "$expression && !$condition" }
            $visibility.Add($override)
        }
    }
    $controller.part_visibility = $visibility.ToArray()
}

$manifest = [ordered]@{
    format_version = 2
    header = [ordered]@{
        name = 'LeviSkull Head Mask'
        description = 'Visibility mask for LeviSkull preview and placed heads (Bedrock 26.60)'
        uuid = $config.id
        version = $version
        min_engine_version = @(1, 26, 60)
    }
    modules = @([ordered]@{type = 'resources'; uuid = $config.module_id; version = $version})
}

$files = [ordered]@{'manifest.json' = ($manifest | ConvertTo-Json -Depth 20 -Compress)}
foreach ($name in 'player','persona') {
    $file = Read-Sample "render_controllers/$name.render_controllers.json"
    $count = 0
    foreach ($controller in $file.render_controllers.GetEnumerator()) {
        if ($controller.Key -notmatch '\.third_person(?:_spectator)?$') { continue }
        Add-SkullMask $controller.Value
        $count++
    }
    $expected = if ($name -eq 'player') { 2 } else { 4 }
    if ($count -ne $expected) { throw "Unexpected $name controller count: $count" }
    $files["render_controllers/$name.render_controllers.json"] = ($file | ConvertTo-Json -Depth 40 -Compress)
}
# The native cape pass uses this animated bone even when a controller hides the body mesh.
$animations = Read-Sample 'animations/player.animation.json'
$cape = $animations.animations['animation.player.cape']
if (!$cape.bones.cape -or $cape.bones.cape.Contains('scale')) { throw 'Unexpected stock cape animation.' }
$cape.bones.cape.scale = "$condition ? 0.0 : 1.0"
# This clip is active in third person. Align the original head with the block without moving its
# lighting origin below ground, and keep the placement offset out of the preview and real players.
if ($cape.bones.Contains('root')) { throw 'Unexpected root channel in stock cape animation.' }
$cape.bones.root = [ordered]@{position = @(0, "$placedCondition ? -24.0 : 0.0", 0)}
$files['animations/leviskull.player.animation.json'] = ([ordered]@{
    format_version = $animations.format_version
    animations = [ordered]@{'animation.player.cape' = $cape}
} | ConvertTo-Json -Depth 20 -Compress)

$files['NOTICES.txt'] = @"
LeviSkull resource-pack adaptation of Mojang Bedrock Samples v1.26.60.5.
Source commit: $($config.sample_commit)
https://github.com/Mojang/bedrock-samples
Original Bedrock sample content (c) Mojang AB. Subject to the Minecraft EULA.
Changes: per-actor part visibility, cape scale and placed root offset only. No skins, models, textures or audio are included.
"@

$final = [IO.Path]::GetFullPath($OutputPath)
New-Item -ItemType Directory -Path ([IO.Path]::GetDirectoryName($final)) -Force | Out-Null
$temporary = "$final.new-$([guid]::NewGuid().ToString('N'))"
$stream = [IO.File]::Open($temporary, [IO.FileMode]::CreateNew)
try {
    $archive = [IO.Compression.ZipArchive]::new($stream, [IO.Compression.ZipArchiveMode]::Create, $true)
    try {
        foreach ($item in $files.GetEnumerator()) {
            $entry = $archive.CreateEntry($item.Key, [IO.Compression.CompressionLevel]::Optimal)
            $writer = [IO.StreamWriter]::new($entry.Open(), $utf8)
            try { $writer.Write($item.Value) } finally { $writer.Dispose() }
        }
    } finally { $archive.Dispose() }
} finally { $stream.Dispose() }
$check = [IO.Compression.ZipFile]::OpenRead($temporary)
try {
    if ($check.Entries.Count -ne $files.Count) { throw 'Pack entry count mismatch.' }
    foreach ($item in $files.GetEnumerator()) {
        $entry = $check.GetEntry($item.Key)
        if (!$entry) { throw "Missing pack entry: $($item.Key)" }
        $reader = [IO.StreamReader]::new($entry.Open(), $utf8)
        try {
            if ($reader.ReadToEnd() -cne $item.Value) { throw "Pack entry verification failed: $($item.Key)" }
        } finally { $reader.Dispose() }
    }
} finally { $check.Dispose() }
[IO.File]::Move($temporary,$final,$true)
Get-FileHash -Algorithm SHA256 -LiteralPath $final
