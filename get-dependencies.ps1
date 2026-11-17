param()
# Provides the md4c source in the git-ignored native\md4c folder. The archive comes
# from the download cache, the WAVEDSP_DEPS_MIRROR folder or its pinned URL (all
# checked against the SHA-256 in native-dependencies.json). If the pinned archive has
# disappeared upstream, the newest md4c tag is used with a warning, and if nothing
# works the script stops with an error saying what to do (download-helper.ps1).
# CMakeLists.txt compiles native\md4c when it exists. A stamp file skips the
# unpacking when native\md4c already holds the same archive.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$lock = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'native-dependencies.json') -Raw | ConvertFrom-Json
$cache = Join-Path $PSScriptRoot 'artifacts\downloads'
$target = Join-Path $PSScriptRoot 'native\md4c'
. (Join-Path $PSScriptRoot 'download-helper.ps1')

$md4c = Get-Dependency -Name 'md4c' -Entry $lock.md4c -Cache $cache -FileName { param($v) "md4c-$v.tar.gz" } -Latest {
    # md4c publishes tags (v0.6.0, release-0.5.3, ...), not GitHub release assets.
    $tags = Invoke-GitHubApi 'repos/mity/md4c/tags?per_page=30'
    $tag = $tags | Where-Object { ($_.name -replace '^\D+', '') -as [version] } |
        Sort-Object { [version]($_.name -replace '^\D+', '') } -Descending | Select-Object -First 1
    if (-not $tag) { throw 'mity/md4c has no version tags.' }
    [pscustomobject]@{ Version = $tag.name; Url = "https://codeload.github.com/mity/md4c/tar.gz/$($tag.name)" }
}

$stampText = "md4c $($md4c.Version) $($md4c.Sha256)"
$stamp = Join-Path $target 'dependency.stamp'
if ((Test-Path -LiteralPath (Join-Path $target 'src\md4c.c')) -and (Test-Path -LiteralPath $stamp) -and
    ((Get-Content -LiteralPath $stamp -Raw).Trim() -eq $stampText)) {
    Write-Output "md4c $($md4c.Version) is ready."
    return
}

$stage = Join-Path $PSScriptRoot ('artifacts\md4c-' + [guid]::NewGuid().ToString('N'))
try {
    [IO.Directory]::CreateDirectory($stage) | Out-Null
    # Windows' bsdtar unpacks .tar.gz without extra tools.
    & tar.exe -xzf $md4c.Path -C $stage
    if ($LASTEXITCODE -ne 0) { throw "md4c $($md4c.Version) extraction failed." }
    $source = Get-ChildItem -LiteralPath $stage -Directory | Select-Object -First 1 -ExpandProperty FullName
    foreach ($name in @('src\md4c.c', 'src\md4c.h', 'src\entity.c', 'LICENSE.md')) {
        if (-not $source -or -not (Test-Path -LiteralPath (Join-Path $source $name))) { throw "The md4c $($md4c.Version) archive has no $name." }
    }
    if (Test-Path -LiteralPath $target) { Remove-Item -LiteralPath $target -Recurse -Force }
    [IO.Directory]::CreateDirectory((Split-Path $target)) | Out-Null
    Move-Item -LiteralPath $source -Destination $target
    [IO.File]::WriteAllText($stamp, $stampText)
}
finally {
    if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
}
$note = if ($md4c.Pinned) { 'Verified' } else { 'Prepared (not pinned, see the warning above)' }
Write-Output "$note md4c $($md4c.Version)."
