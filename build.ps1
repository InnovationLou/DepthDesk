param(
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')]
    [string]$Config = 'Release',
    [switch]$Run
)
$ErrorActionPreference = 'Stop'

# Prefer the tools that ship with the local Visual Studio C++ workload.
$locator = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$cmake = $null
if (Test-Path -LiteralPath $locator) {
    $cmake = & $locator -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' |
        Select-Object -First 1
}
if (-not $cmake) {
    $cmake = (Get-Command 'cmake.exe' -ErrorAction Stop).Source
}
$ctest = Join-Path (Split-Path -Parent $cmake) 'ctest.exe'
$build = Join-Path $PSScriptRoot 'build'

& $cmake -S $PSScriptRoot -B $build -A x64 -DBUILD_TESTING=ON
if ($LASTEXITCODE) { throw "CMake configuration failed ($LASTEXITCODE)." }
& $cmake --build $build --config $Config --parallel
if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)." }
& $ctest --test-dir $build -C $Config --output-on-failure
if ($LASTEXITCODE) { throw "Tests failed ($LASTEXITCODE)." }

$exe = Join-Path $build "$Config\DepthDesk.exe"
Write-Host "Ready: $exe"
if ($Run) { Start-Process -FilePath $exe }
