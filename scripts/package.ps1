param(
    [ValidateSet('x64', 'x86', 'arm64')]
    [string]$Architecture = 'x64',

    [ValidateSet('Release', 'Debug')]
    [string]$Configuration = 'Release',

    [string]$DbgEngSource,

    [string]$WprSource
)

$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
$buildDirectory = Join-Path $projectRoot "build-$Architecture"
$outputDirectory = Join-Path $projectRoot "out\DbgEng-CLI-win-$Architecture"
$runtimeDirectory = Join-Path $outputDirectory "runtime\$Architecture"

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
    throw "Visual Studio locator not found: $vswhere"
}

$requiredTools = if ($Architecture -eq 'arm64') {
    'Microsoft.VisualStudio.Component.VC.Tools.ARM64'
} else {
    'Microsoft.VisualStudio.Component.VC.Tools.x86.x64'
}

$installation = & $vswhere -latest -products * -requires $requiredTools -format json |
    ConvertFrom-Json |
    Select-Object -First 1
if (-not $installation) {
    throw "Visual Studio C++ Build Tools not found for $Architecture"
}

$devShellModule = Join-Path $installation.installationPath 'Common7\Tools\Microsoft.VisualStudio.DevShell.dll'
Import-Module $devShellModule

$toolArchitecture = if ($Architecture -eq 'x64') { 'amd64' } else { $Architecture }
Enter-VsDevShell -VsInstanceId $installation.instanceId -SkipAutomaticLocation -Arch $toolArchitecture -HostArch amd64

cmake -S $projectRoot -B $buildDirectory -G Ninja "-DCMAKE_BUILD_TYPE=$Configuration"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit code $LASTEXITCODE" }

cmake --build $buildDirectory --config $Configuration
if ($LASTEXITCODE -ne 0) { throw "CMake build failed with exit code $LASTEXITCODE" }

if ($Architecture -ne 'arm64') {
    ctest --test-dir $buildDirectory --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw "Tests failed with exit code $LASTEXITCODE" }
}

if (-not $WprSource) {
    $wptRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Windows Performance Toolkit'

    if ($Architecture -eq 'x64') {
        $WprSource = Join-Path $wptRoot 'windowsperformancerecordercontrol.dll'
    } else {
        $redistributables = Join-Path $wptRoot 'Redistributables'
        $wptPackage = Get-ChildItem -LiteralPath $redistributables -Filter "WPT$Architecture (OnecoreUAP)-*.msi" -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if (-not $wptPackage) {
            throw "Windows Performance Toolkit redistributable package not found for $Architecture"
        }

        $wptExtractDirectory = Join-Path $buildDirectory 'wpt-runtime'
        New-Item -ItemType Directory -Path $wptExtractDirectory -Force | Out-Null
        $msiArguments = @(
            '/a',
            ('"' + $wptPackage.FullName + '"'),
            '/qn',
            ('TARGETDIR="' + $wptExtractDirectory + '"')
        )
        $msiProcess = Start-Process msiexec.exe -ArgumentList $msiArguments -Wait -PassThru -WindowStyle Hidden
        if ($msiProcess.ExitCode -ne 0) {
            throw "WPT runtime extraction failed with exit code $($msiProcess.ExitCode). Run packaging from an elevated PowerShell session or pass -WprSource."
        }

        $WprSource = Get-ChildItem -LiteralPath $wptExtractDirectory -Recurse -File |
            Where-Object { $_.Name -ieq 'WindowsPerformanceRecorderControl.dll' } |
            Select-Object -First 1 -ExpandProperty FullName
    }
}

if (-not $WprSource -or -not (Test-Path -LiteralPath $WprSource -PathType Leaf)) {
    throw "Windows Performance Recorder control DLL not found: $WprSource"
}

New-Item -ItemType Directory -Path $outputDirectory -Force | Out-Null
Copy-Item -LiteralPath (Join-Path $buildDirectory 'dbgeng-host.exe') -Destination $outputDirectory -Force

$stageArguments = @{
    Architecture = $Architecture
    Destination = $runtimeDirectory
}
if ($DbgEngSource) {
    $stageArguments.Source = $DbgEngSource
}
$stageArguments.WprSource = $WprSource
& (Join-Path $PSScriptRoot 'stage-runtime.ps1') @stageArguments

Write-Output $outputDirectory
