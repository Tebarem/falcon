[CmdletBinding()]
param(
    # The engine to build the scene with (its editor, run hidden).
    [string]$Falcon
)

# Builds the game's scene from nothing: Tools/build_scene.py writes the arena's heightmap and an
# editor script, and the editor runs that script hidden: it makes the terrain, paints it, places
# the props and lights, and saves Scenes/Main (its edits and terrain are committed; the cooked
# .fpak and .fvt are rebuilt by the engine whenever they are missing). Run it after changing
# build_scene.py or the props' models. Takes about a minute. Wants python (3) on PATH.

$ErrorActionPreference = 'Stop'

$project = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $project '../..'))
if (-not $Falcon) { $Falcon = Join-Path $repoRoot 'build/profile/bin/falcon.exe' }
if (-not (Test-Path -LiteralPath $Falcon)) { throw "No engine at $Falcon (build it, or pass -Falcon)." }

# From nothing: the scene's edits and terrain go, so nothing is placed twice.
foreach ($old in 'Scenes/Main.edits.json', 'Scenes/Main.terrain', 'Scenes/Main.fpak', 'Scenes/Main.fvt') {
    $path = Join-Path $project $old
    if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
}

python (Join-Path $PSScriptRoot 'build_scene.py')
if ($LASTEXITCODE -ne 0) { throw "build_scene.py failed (exit code $LASTEXITCODE)." }

$log = Join-Path $project 'Cache/build_scene.log'
# (a windowed program: piped, so PowerShell waits for it and has its exit code)
$ErrorActionPreference = 'Continue'
& $Falcon --hidden --editor --no-prefs --no-relaunch --project $project `
    --editor-script (Join-Path $project 'Cache/build_scene.json') --frames 1000000 2>&1 |
    ForEach-Object { "$_" } | Out-File -LiteralPath $log -Encoding utf8
$exit = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
# What the editor said about the steps (a step it refused says why).
Get-Content -LiteralPath $log | Where-Object { $_ -match '^editor: (notice|error)|\[error\]|\[warn\]' } |
    Select-Object -Last 30 | ForEach-Object { Write-Host $_ }
if ($exit -ne 0) { throw "The editor run failed (exit code $exit): see Cache/build_scene.log." }
Write-Host "Scene built: Scenes/Main (a picture of it: Cache/build_scene.png)"
