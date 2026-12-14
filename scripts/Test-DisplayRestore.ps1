[CmdletBinding()]
param(
    [string]$Executable = (Join-Path $PSScriptRoot '../build/release/bin/InkHorn.exe'),
    [ValidateRange(1,3)][int]$Runs = 1,
    [switch]$SyntheticOnly
)
$ErrorActionPreference = 'Stop'
$projectDirectory = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$source = (Resolve-Path -LiteralPath $Executable).Path
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$root = Join-Path $projectDirectory "build/display-restore-$stamp"
$flag = if ($SyntheticOnly) { '--display-lifecycle-test' } else { '--display-pdf-test' }
for ($run = 1; $run -le $Runs; ++$run) {
    $output = Join-Path $root "run-$run"
    New-Item -ItemType Directory -Path $output -Force | Out-Null
    $copy = Join-Path $output 'InkHorn.exe'
    Copy-Item -LiteralPath $source -Destination $copy
    Write-Output "Testing on the current desktop; generated data only. Logs: $output"
    $process = Start-Process -FilePath $copy -ArgumentList $flag -WorkingDirectory $output -WindowStyle Hidden -PassThru
    if (-not $process.WaitForExit(45000)) {
        throw "Test timed out. Process $($process.Id) is preserved for stack sampling. Logs: $output"
    }
    if ($process.ExitCode -ne 0) { throw "Display test exit=$($process.ExitCode). Logs: $output" }
    Get-Content -LiteralPath (Join-Path $output 'display-lifecycle-results.txt') -Tail 4
}
Write-Output 'Passing this test does not replace manual taskbar, pen, or mixed-DPI testing.'
