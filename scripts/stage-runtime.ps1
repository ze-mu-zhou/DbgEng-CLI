param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('x64', 'x86', 'arm64')]
    [string]$Architecture,

    [Parameter(Mandatory = $true)]
    [string]$Destination,

    [string]$Source,

    [string]$WprSource
)

$ErrorActionPreference = 'Stop'

if (-not $Source) {
    $kitsRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Debuggers'
    $Source = Join-Path $kitsRoot $Architecture
}

if (-not $WprSource) {
    if ($Architecture -ne 'x64') {
        throw "Pass the $Architecture WindowsPerformanceRecorderControl.dll with -WprSource"
    }
    $WprSource = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\Windows Performance Toolkit\windowsperformancerecordercontrol.dll'
}

$sourcePath = [System.IO.Path]::GetFullPath($Source)
$wprSourcePath = [System.IO.Path]::GetFullPath($WprSource)
$destinationPath = [System.IO.Path]::GetFullPath($Destination)

if (-not (Test-Path -LiteralPath $sourcePath -PathType Container)) {
    throw "Debugging Tools runtime directory not found: $sourcePath"
}

if (-not (Test-Path -LiteralPath $wprSourcePath -PathType Leaf)) {
    throw "Windows Performance Recorder control DLL not found: $wprSourcePath"
}

$files = @(
    'dbgeng.dll',
    'dbgcore.dll',
    'dbgmodel.dll',
    'dbghelp.dll',
    'srcsrv.dll',
    'symsrv.dll'
)

New-Item -ItemType Directory -Path $destinationPath -Force | Out-Null

foreach ($file in $files) {
    $sourceFile = Join-Path $sourcePath $file
    if (-not (Test-Path -LiteralPath $sourceFile -PathType Leaf)) {
        throw "Required redistributable file not found: $sourceFile"
    }
    Copy-Item -LiteralPath $sourceFile -Destination (Join-Path $destinationPath $file) -Force
}

Copy-Item -LiteralPath $wprSourcePath -Destination (Join-Path $destinationPath 'WindowsPerformanceRecorderControl.dll') -Force

Write-Output $destinationPath
