<#
Builds the mod with its tests, runs them in a private copy of the game, and
then builds the installable package without them.

The game copy lives in build\runtime, saves to %LOCALAPPDATA%\AutoTextureReloaderTest
and never touches the installed game or its saves. It runs muted and in the
background; see tests\quiet-host.
#>
[CmdletBinding()]
param(
    [string]$GameDirectory = 'C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash',
    # Also measure speed. Takes about a minute and wants an otherwise idle computer.
    [switch]$Benchmark,
    [int]$Jobs = [Math]::Max(1, [Environment]::ProcessorCount - 2)
)

$ErrorActionPreference = 'Stop'

$projectDirectory = Split-Path -Parent $PSScriptRoot
$buildDirectory = Join-Path $projectDirectory 'build'
$runtimeDirectory = Join-Path $buildDirectory 'runtime'
$resultsDirectory = Join-Path $buildDirectory 'runtime-results'
$testExecutable = Join-Path $runtimeDirectory 'AutoTextureReloaderTest.exe'
$packageName = 'snix.auto_texture_reloader.geode'

foreach ($required in 'GeometryDash.exe', 'Geode.dll', 'Resources', 'geode\resources\geode.loader') {
    if (-not (Test-Path -LiteralPath (Join-Path $GameDirectory $required))) {
        throw "GameDirectory must contain Geometry Dash with Geode installed; $required is missing from $GameDirectory."
    }
}
if (Get-Process -Name AutoTextureReloaderTest -ErrorAction SilentlyContinue) {
    throw 'An isolated AutoTextureReloaderTest process is already running.'
}

# Geode 6.1.0's headers need Clang; it uses the headers and linker of Visual Studio.
function Use-Compiler {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio with the C++ workload is required.' }
    $visualStudio = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $visualStudio) { throw 'Visual Studio with the C++ workload is required.' }
    # vcvars64.bat runs vswhere itself.
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"
    cmd /c "`"$visualStudio\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -LiteralPath "env:$($Matches[1])" -Value $Matches[2] }
    }
    $clang = @(
        "$env:ProgramFiles\LLVM\bin\clang-cl.exe"
        "$visualStudio\VC\Tools\Llvm\x64\bin\clang-cl.exe"
        (Get-Command clang-cl.exe -ErrorAction SilentlyContinue).Source
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -First 1
    if (-not $clang) { throw 'LLVM (clang-cl.exe) is required.' }
    $env:PATH = "$(Split-Path $clang);$env:PATH"
    $clang.Replace('\', '/')
}

function Invoke-Build([string]$Source, [string]$Name, [string[]]$Options) {
    # Windows PowerShell treats anything a program writes to stderr as an error.
    $ErrorActionPreference = 'Continue'
    $directory = Join-Path $buildDirectory $Name
    $log = Join-Path $buildDirectory "$Name.log"
    & cmake -S $Source -B $directory -G Ninja -DCMAKE_BUILD_TYPE=Release `
        "-DCMAKE_C_COMPILER=$compiler" "-DCMAKE_CXX_COMPILER=$compiler" `
        -DCMAKE_CXX_SCAN_FOR_MODULES=OFF -DFMT_MODULE=OFF @Options *> $log
    if ($LASTEXITCODE) { throw "CMake configuration failed; see $log." }
    & cmake --build $directory --parallel $Jobs *>> $log
    if ($LASTEXITCODE) { throw "Build failed; see $log." }
    $directory
}

function Copy-IsolatedGame([string[]]$Packages) {
    New-Item -ItemType Directory -Force -Path $resultsDirectory,
        "$runtimeDirectory\geode\mods", "$runtimeDirectory\geode\resources" | Out-Null
    Copy-Item -LiteralPath (Join-Path $GameDirectory 'GeometryDash.exe') -Destination $testExecutable
    Get-ChildItem -LiteralPath $GameDirectory -Filter '*.dll' |
        Where-Object Name -ne 'legacy.dll' | Copy-Item -Destination $runtimeDirectory
    Copy-Item -LiteralPath (Join-Path $GameDirectory 'steam_appid.txt') -Destination $runtimeDirectory
    # Mirrors, so files left behind by an interrupted run disappear.
    foreach ($folder in 'Resources', 'geode\resources\geode.loader') {
        & robocopy (Join-Path $GameDirectory $folder) (Join-Path $runtimeDirectory $folder) /MIR /MT /NFL /NDL /NJH /NJS /NP | Out-Null
        if ($LASTEXITCODE -ge 8) { throw "Copying $folder failed." }
    }
    Remove-Item -Path "$runtimeDirectory\geode\mods\*.geode"
    Copy-Item -LiteralPath $Packages -Destination "$runtimeDirectory\geode\mods"
}

function Invoke-GameTest([string]$LaunchFlag, [string]$ReportName, [int]$Timeout = 120) {
    $reportPath = Join-Path $resultsDirectory $ReportName
    if (Test-Path -LiteralPath $reportPath) { Remove-Item -LiteralPath $reportPath }
    $process = & "$PSScriptRoot\Start-Quietly.ps1" -Executable $testExecutable -Arguments "--geode:$LaunchFlag"
    if (-not $process.WaitForExit($Timeout * 1000)) {
        Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
        throw "$LaunchFlag did not finish within $Timeout seconds; see build\runtime\geode\logs."
    }
    # The game returns 1 after a normal shutdown, so the report decides.
    if ($process.ExitCode -notin 0, 1) { throw "$LaunchFlag ended with exit code $($process.ExitCode)." }
    if (-not (Test-Path -LiteralPath $reportPath)) { throw "$LaunchFlag did not produce $reportPath." }
    $report = Get-Content -LiteralPath $reportPath
    $failed = @($report -match '^FAIL ')
    $passed = @($report -match '^PASS ').Count
    if ($failed -or -not $passed -or $report -notcontains 'RESULT PASS') {
        throw "$LaunchFlag failed; see ${reportPath}:`n$($failed -join "`n")"
    }
    Write-Output ('{0,-36} {1,4} checks passed' -f $LaunchFlag, $passed)
}

# Without Steam, the game ends at once and does not say why.
if (-not (Get-Process -Name steam -ErrorAction SilentlyContinue)) { throw 'Steam must be running, and signed in to an account with Geometry Dash.' }

$compiler = Use-Compiler
New-Item -ItemType Directory -Force -Path $buildDirectory | Out-Null

$tests = Invoke-Build $projectDirectory 'tests' '-DATR_RUNTIME_TESTS=ON', '-DATR_BUILD_TESTS=ON'
$quietHost = Invoke-Build "$PSScriptRoot\quiet-host" 'quiet-host' @()

& ctest --test-dir $tests --output-on-failure
if ($LASTEXITCODE) { throw 'The standalone tests failed.' }

Copy-IsolatedGame "$tests\$packageName", "$quietHost\snix.atr_quiet_host.geode"
# One at a time: all of them use the same save folder, and some measure time.
Invoke-GameTest 'auto-texture-scenario-tests' 'scenario-tests.txt'
Invoke-GameTest 'auto-texture-tests' 'runtime-tests.txt'
Invoke-GameTest 'auto-texture-reload-tests' 'reload-lifecycle-tests.txt'
Invoke-GameTest 'auto-texture-performance-tests' 'performance-tests.txt'
if ($Benchmark) { Invoke-GameTest 'auto-texture-benchmark' 'benchmark.txt' 240 }

$release = Invoke-Build $projectDirectory 'release' '-DATR_RUNTIME_TESTS=OFF', '-DATR_BUILD_TESTS=OFF'
Write-Output "Installable package: $release\$packageName"
