[CmdletBinding()]
param(
    # Only the models whose names match (wildcards), e.g. -Only gnat or -Only 'prop_*'.
    [string]$Only = '*'
)

# Builds the game's models: each Tools/models/<name>.forma goes through Sculta
# (scripts/fetch-sculta.ps1 fetches and builds it) into Assets/Models/<name>.glb, with a four-view
# picture of it in Cache/ModelPreviews/<name>.png to look at. Sculta checks every part is a closed
# solid (--strict); a model that isn't stops the build. The .glb files are committed, so this is
# only needed after changing a model. The engine cooks them into the scene the next time the
# project opens.
#
# In a model: forward is +Y and up is +Z (exported as the engine's -Z and +Y). Each named part
# becomes one mesh the game refers to by that name, so names are unique across all models and a
# part has one material.

$ErrorActionPreference = 'Stop'

$project = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $project '../..'))
$forma = Join-Path $repoRoot 'external/sculta/target/release/forma.exe'
if (-not (Test-Path -LiteralPath $forma)) {
    throw "Sculta is not built: run scripts/fetch-sculta.ps1 first."
}

$models = Join-Path $project 'Assets/Models'
$previews = Join-Path $project 'Cache/ModelPreviews'
New-Item -ItemType Directory -Force -Path $models, $previews | Out-Null

$failed = @()
foreach ($source in Get-ChildItem -LiteralPath (Join-Path $PSScriptRoot 'models') -Filter '*.forma' | Sort-Object Name) {
    $name = $source.BaseName
    if ($name -notlike $Only) { continue }
    $out = Join-Path $models "$name.glb"
    $picture = Join-Path $previews "$name.png"
    # (the tool reports errors on stderr: read as text, and judged by its exit code)
    $ErrorActionPreference = 'Continue'
    $report = & $forma eval --strict --scene --out $out --render $picture $source.FullName 2>&1 | ForEach-Object { "$_" }
    $ErrorActionPreference = 'Stop'
    if ($LASTEXITCODE -ne 0) {
        $failed += $name
        Write-Host "FAILED $name (exit code $LASTEXITCODE)"
        $report | ForEach-Object { Write-Host "  $_" }
    } else {
        Write-Host "$name -> Assets/Models/$name.glb"
        $report | Where-Object { $_ -match '^- ' } | ForEach-Object { Write-Host "  $_" }
    }
}
if ($failed.Count -gt 0) {
    throw "Models that did not build: $($failed -join ', ')"
}
