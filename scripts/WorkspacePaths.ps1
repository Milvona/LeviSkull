function Get-LeviSkullLocalRoot {
    $source = Split-Path $PSScriptRoot -Parent
    $local = if ($env:LEVISKULL_WORKSPACE) {
        [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($env:LEVISKULL_WORKSPACE, $source))
    } else {
        "${source}-local"
    }
    if ($local -ieq [IO.Path]::GetPathRoot($local) -or $local -ieq $source -or
        $local.StartsWith("$source\", [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Set LEVISKULL_WORKSPACE to a directory outside the source tree.'
    }
    return $local
}
