[CmdletBinding()]
param()

# Fetches and builds Sculta (github.com/wrong-nebula/sculta, GPL-3.0-or-later; published as Forma
# until v0.4.x, and its program is still called forma): the headless modelling tool that makes the
# sample game's models (samples/Dronefall/Tools/build_models.ps1 runs each Tools/models/*.forma
# through it). Falcon neither links nor ships it: only the .glb files it writes are committed, so
# this is needed only to change a model. Wants git and cargo (Rust 1.82 or newer) on PATH.
# The source goes to external/sculta at a pinned commit; the program is
# external/sculta/target/release/forma.exe.

$ErrorActionPreference = 'Stop'

$repoRoot = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$scultaRoot = Join-Path $repoRoot 'external/sculta'
$url = 'https://github.com/wrong-nebula/sculta.git'
$tag = 'v0.4.6'
$commit = '48d3a9879a6b3662c47b7647edee0e91d1ef3d6c'
$program = Join-Path $scultaRoot 'target/release/forma.exe'

foreach ($tool in 'git', 'cargo') {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "$tool is not on PATH (Sculta is built from source)."
    }
}

function Get-Head {
    if (-not (Test-Path -LiteralPath (Join-Path $scultaRoot '.git'))) { return '' }
    (git -C $scultaRoot rev-parse HEAD).Trim()
}

if ((Get-Head) -ne $commit) {
    if (Test-Path -LiteralPath $scultaRoot) {
        Remove-Item -LiteralPath $scultaRoot -Recurse -Force
    }
    Write-Host "Cloning Sculta $tag..."
    git -c advice.detachedHead=false clone --quiet --depth 1 --branch $tag $url $scultaRoot
    if ($LASTEXITCODE -ne 0) { throw "git clone of $url failed (exit code $LASTEXITCODE)." }
    $head = Get-Head
    if ($head -ne $commit) {
        throw "Sculta $tag is at $head, not the pinned $commit: the tag moved. Look before building it."
    }
} elseif (Test-Path -LiteralPath $program) {
    Write-Host "Sculta: $program (up to date)"
    return
}

Write-Host 'Building Sculta (about 20 s)...'
cargo build --release --locked --manifest-path (Join-Path $scultaRoot 'Cargo.toml') -p forma-cli
if ($LASTEXITCODE -ne 0) { throw "cargo build failed (exit code $LASTEXITCODE)." }

Write-Host "Sculta: $program"
