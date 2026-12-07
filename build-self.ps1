param(
    [string]$Output = "out\featherpack.exe",
    [switch]$SkipBuild,
    [switch]$Aot
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Push-Location $Root

try {
    if (-not $SkipBuild) {
        $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
        if (-not (Test-Path $vswhere)) {
            throw "vswhere.exe not found at $vswhere"
        }
        $vsPath = & $vswhere -latest -property installationPath
        if (-not $vsPath) {
            throw "No Visual Studio installation found"
        }
        $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"
        if (-not (Test-Path $vcvars)) {
            throw "vcvars64.bat not found at $vcvars"
        }

        Write-Host "[build-self] Building native targets (stubs & packhost.felib.dll)..."
        if (-not (Test-Path (Join-Path $Root "build\build.ninja"))) {
            cmd /c "call `"$vcvars`" >nul && cd /d `"$Root`" && meson setup build"
            if ($LASTEXITCODE -ne 0) { throw "meson setup failed with exit code $LASTEXITCODE" }
        }
        cmd /c "call `"$vcvars`" >nul && cd /d `"$Root`" && meson compile -C build"
        if ($LASTEXITCODE -ne 0) { throw "meson compile failed with exit code $LASTEXITCODE" }
    }

    Write-Host "[build-self] Self-packing FeatherPack -> $Output ..."
    $packArgs = @(
        "scripts\main.fe",
        "-o", $Output,
        "--modules", "build",
        "--add-asset", "build\featherpack-stub.exe",
        "--add-asset", "build\featherpack-stub-gui.exe",
        "-v"
    )
    if ($Aot) {
        $packArgs += "--aot"
    }
    & (Join-Path $Root "featherpack.cmd") @packArgs

    if ($LASTEXITCODE -ne 0) {
        throw "Self-packing failed with exit code $LASTEXITCODE"
    }

    Write-Host "[build-self] Success! Standalone executable ready at: $(Resolve-Path $Output)"
} finally {
    Pop-Location
}
