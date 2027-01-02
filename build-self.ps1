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

        Write-Host "[build-self] Building Release native targets (stubs & packhost.felib.dll)..."
        $MesonAction = if (Test-Path (Join-Path $Root "build\build.ninja")) { "configure" } else { "setup" }
        cmd /c "call `"$vcvars`" >nul && cd /d `"$Root`" && meson $MesonAction build --buildtype=release --optimization=3 -Db_lto=true"
        if ($LASTEXITCODE -ne 0) { throw "meson $MesonAction failed with exit code $LASTEXITCODE" }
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
    if (Test-Path "build\featherpack-stub-aot.exe") {
        $packArgs += @("--add-asset", "build\featherpack-stub-aot.exe")
    }
    if (Test-Path "build\featherpack-stub-aot-gui.exe") {
        $packArgs += @("--add-asset", "build\featherpack-stub-aot-gui.exe")
    }
    if (Test-Path "build\libfeatherpack_stub_static.a") {
        $packArgs += @("--add-asset", "build\libfeatherpack_stub_static.a")
    }
    if (Test-Path "build\libfeatherpack_stub_static_gui.a") {
        $packArgs += @("--add-asset", "build\libfeatherpack_stub_static_gui.a")
    }
    if (Test-Path "build\subprojects\zstd-1.6.0\build\meson\lib\libzstd.a") {
        $packArgs += @("--add-asset", "build\subprojects\zstd-1.6.0\build\meson\lib\libzstd.a")
    }
    if (Test-Path "build\feather-build-path.txt") {
        $featherBuildDir = (Get-Content "build\feather-build-path.txt" -Raw).Trim()
        if ($featherBuildDir -and -not (Test-Path (Join-Path $featherBuildDir "libfeather.a"))) {
            foreach ($dll in @("feather_compiler.dll", "feather_codegen.dll")) {
                $dllPath = Join-Path $featherBuildDir $dll
                if (Test-Path $dllPath) {
                    $packArgs += @("--add-binary", $dllPath)
                }
            }
            if (-not $Aot -and (Test-Path "build\featherpack-stub-aot.exe")) {
                $Aot = $true
            }
        }
    }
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
