[CmdletBinding()]
param(
    [string]$GameDirectory = 'C:\Program Files (x86)\Steam\steamapps\common\Geometry Dash'
)

$ErrorActionPreference = 'Stop'

$projectDirectory = Split-Path -Parent $PSScriptRoot
$buildDirectory = Join-Path $projectDirectory 'build'
$runtimeDirectory = Join-Path $buildDirectory 'runtime'
$resultsDirectory = Join-Path $buildDirectory 'runtime-results'
$testExecutable = Join-Path $runtimeDirectory 'AutoTextureReloaderTest.exe'
$testPackage = Join-Path $buildDirectory 'snix.auto_texture_reloader.geode'
$reportPath = Join-Path $resultsDirectory 'runtime-tests.txt'

New-Item -ItemType Directory -Force -Path $buildDirectory | Out-Null

$buildFullPath = [System.IO.Path]::GetFullPath($buildDirectory)
$runtimeFullPath = [System.IO.Path]::GetFullPath($runtimeDirectory)
$resultsFullPath = [System.IO.Path]::GetFullPath($resultsDirectory)
$runtimePrefix = $buildFullPath.TrimEnd([System.IO.Path]::DirectorySeparatorChar) +
    [System.IO.Path]::DirectorySeparatorChar
if (-not $runtimeFullPath.StartsWith($runtimePrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to use runtime directory outside the project build directory: $runtimeFullPath"
}
if (-not $resultsFullPath.StartsWith($runtimePrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to use results directory outside the project build directory: $resultsFullPath"
}

$gameFullPath = [System.IO.Path]::GetFullPath($GameDirectory)
if (-not (Test-Path -LiteralPath (Join-Path $gameFullPath 'GeometryDash.exe'))) {
    throw 'GameDirectory must contain Geometry Dash.exe.'
}
if (-not (Test-Path -LiteralPath (Join-Path $gameFullPath 'Geode.dll'))) {
    throw 'GameDirectory must contain Geometry Dash with Geode installed.'
}
if (-not (Test-Path -LiteralPath (Join-Path $gameFullPath 'Resources'))) {
    throw 'GameDirectory must contain its Resources directory.'
}
if (-not (Test-Path -LiteralPath (Join-Path $gameFullPath 'geode\resources\geode.loader'))) {
    throw 'GameDirectory must contain geode\resources\geode.loader.'
}

if (Get-Process -Name AutoTextureReloaderTest -ErrorAction SilentlyContinue) {
    throw 'An isolated AutoTextureReloaderTest process is already running.'
}

function Build-Mod([bool]$WithTests) {
    $testFlag = if ($WithTests) { 'ON' } else { 'OFF' }
    $configureName = if ($WithTests) { 'configure-runtime-tests.log' } else { 'configure-release.log' }
    $buildName = if ($WithTests) { 'runtime-test-build.log' } else { 'release-build.log' }
    $configureLog = Join-Path $buildDirectory $configureName
    $buildLog = Join-Path $buildDirectory $buildName

    & cmake -S $projectDirectory -B $buildDirectory -G 'Visual Studio 17 2022' -A x64 `
        "-DATR_RUNTIME_TESTS=$testFlag" '-DATR_BUILD_TESTS=ON' *> $configureLog
    if ($LASTEXITCODE -ne 0) {
        throw "CMake configuration failed; see $configureLog."
    }

    & cmake --build $buildDirectory --config Release --parallel 8 *> $buildLog
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed; see $buildLog."
    }
}

function Copy-IsolatedGame {
    if (Test-Path -LiteralPath $runtimeDirectory) {
        Remove-Item -LiteralPath $runtimeDirectory -Recurse -Force
    }
    if (Test-Path -LiteralPath $resultsDirectory) {
        Remove-Item -LiteralPath $resultsDirectory -Recurse -Force
    }

    New-Item -ItemType Directory -Force -Path $runtimeDirectory, $resultsDirectory,
        (Join-Path $runtimeDirectory 'geode\mods'),
        (Join-Path $runtimeDirectory 'geode\resources') | Out-Null

    Copy-Item -LiteralPath (Join-Path $gameFullPath 'GeometryDash.exe') -Destination $testExecutable
    Get-ChildItem -LiteralPath $gameFullPath -Filter '*.dll' |
        Where-Object { $_.Name -ne 'legacy.dll' } |
        Copy-Item -Destination $runtimeDirectory
    Copy-Item -LiteralPath (Join-Path $gameFullPath 'steam_appid.txt') -Destination $runtimeDirectory
    Copy-Item -LiteralPath (Join-Path $gameFullPath 'Resources') -Destination $runtimeDirectory -Recurse -Force
    Copy-Item -LiteralPath (Join-Path $gameFullPath 'geode\resources\geode.loader') `
        -Destination (Join-Path $runtimeDirectory 'geode\resources') -Recurse -Force

    if (-not (Test-Path -LiteralPath $testPackage)) {
        throw "Tests-on package was not produced: $testPackage"
    }
    Copy-Item -LiteralPath $testPackage `
        -Destination (Join-Path $runtimeDirectory 'geode\mods\snix.auto_texture_reloader.geode')
}

function Run-GameTests([string]$LaunchFlag, [string]$ReportName) {
    $reportPath = Join-Path $resultsDirectory $ReportName
    $testStarted = Get-Date
    $testProcess = Start-Process -FilePath $testExecutable -WorkingDirectory $runtimeDirectory `
        -ArgumentList $LaunchFlag -WindowStyle Hidden -PassThru
    $testDeadline = (Get-Date).AddSeconds(180)
    while (-not $testProcess.HasExited -and (Get-Date) -lt $testDeadline) {
        [void]$testProcess.WaitForExit(1000)
    }
    if (-not $testProcess.HasExited) {
        Stop-Process -Id $testProcess.Id -Force -ErrorAction SilentlyContinue
        throw "Isolated game test $LaunchFlag timed out after 180 seconds. Inspect build/runtime/geode/logs."
    }
    $testProcess.Refresh()

    # GD 2.2081 can return 1 after a normal Cocos shutdown. The fresh report
    # is authoritative and must pass in addition to the accepted exit code.
    if ($testProcess.ExitCode -notin 0, 1) {
        throw "Isolated game test failed with exit code $($testProcess.ExitCode)."
    }
    if (-not (Test-Path -LiteralPath $reportPath)) {
        throw "The isolated game did not produce $reportPath."
    }
    $report = Get-Item -LiteralPath $reportPath
    if ($report.LastWriteTime -lt $testStarted) {
        throw "$reportPath is stale from an earlier game run."
    }
    if (-not (Select-String -LiteralPath $reportPath -Pattern '^RESULT PASS$' -Quiet)) {
        throw "The isolated runtime report did not pass:`n$(Get-Content -Raw -LiteralPath $reportPath)"
    }

    $passed = @(Select-String -LiteralPath $reportPath -Pattern '^PASS ').Count
    if ($passed -lt 1) {
        throw 'The isolated runtime report contains no passing checks.'
    }
    Write-Output "$passed automatic texture integration checks passed; engine exited normally ($($testProcess.ExitCode))."
    Write-Output "Fresh report: $reportPath"
}
try {
    Build-Mod $true
    Copy-IsolatedGame
    Run-GameTests '--geode:auto-texture-startup-tests' 'startup-tests.txt'
    Run-GameTests '--geode:auto-texture-tests' 'runtime-tests.txt'
    Run-GameTests '--geode:auto-texture-reload-tests' 'reload-lifecycle-tests.txt'
    Run-GameTests '--geode:auto-texture-performance-tests' 'performance-tests.txt'
}
finally {
    # The installable package must always be rebuilt without the opt-in game
    # harness, even when the isolated run or its checks fail.
    Build-Mod $false
    $cachePath = Join-Path $buildDirectory 'CMakeCache.txt'
    if ((Test-Path -LiteralPath $cachePath) -and
        -not (Select-String -LiteralPath $cachePath -Pattern '^ATR_RUNTIME_TESTS:BOOL=OFF$' -Quiet)) {
        throw 'Final Release configuration did not restore ATR_RUNTIME_TESTS=OFF.'
    }
}
