# Configures and builds a preset inside a VS x64 developer environment.
#   ./build.ps1 [-Preset debug|profile|release] [-Run] [-- args for falcon]
#   ./build.ps1 -Preset web [-Run]    the browser build (docs/building.md; -Run serves the page)
[CmdletBinding()]
param(
    [ValidateSet('debug', 'profile', 'release', 'web')]
    [string] $Preset = 'profile',
    [switch] $Run,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]] $GameArgs
)

# Native tools write progress to stderr; failures are detected via $LASTEXITCODE.
$ErrorActionPreference = 'Continue'
$root = $PSScriptRoot

if (-not $env:VCToolsInstallDir) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path $vswhere) { & $vswhere -latest -products * -property installationPath }
          else { "$env:ProgramFiles\Microsoft Visual Studio\2022\Community" }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found under $vs" }
    cmd /s /c "`"$vcvars`" >nul 2>nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
}

Push-Location $root
try {
    if ($Preset -eq 'web') {
        # What runs while building, and the scripts' API, by the release build; then the page (docs/building.md).
        if (-not $env:EMSDK) { throw 'EMSDK is not set: install Emscripten (docs/building.md) and run its emsdk_env.ps1' }
        cmake --preset release
        if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
        cmake --build --preset release --target falcon_shaderc falcon_schemagen falcon_script_api
        if ($LASTEXITCODE -ne 0) { throw 'build failed' }
    }
    cmake --preset $Preset
    if ($LASTEXITCODE -ne 0) { throw 'configure failed' }
    cmake --build --preset $Preset
    if ($LASTEXITCODE -ne 0) { throw 'build failed' }
    if ($Run -and $Preset -eq 'web') {
        node "$root/tools/web/serve.mjs" "$root/build/web/bin"
        exit $LASTEXITCODE
    }
    if ($Run) {
        # (a windowed program: piped, so PowerShell waits for it and has its exit code)
        & "$root/build/$Preset/bin/falcon.exe" @GameArgs | Out-Host
        exit $LASTEXITCODE
    }
}
finally {
    Pop-Location
}
