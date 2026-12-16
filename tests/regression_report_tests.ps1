#Requires -Version 7.2
[CmdletBinding()]
param([Parameter(Mandatory)][string]$BuildDir)

$ErrorActionPreference = 'Stop'
$buildPath = (Resolve-Path -LiteralPath $BuildDir).Path
$runner = Join-Path $PSScriptRoot 'run_regression.ps1'
$file = Join-Path $buildPath "report-test-$([guid]::NewGuid()).json"
$arguments = @{BuildDir=$buildPath; ReportPath=$file}

# Isolate the runner's failure paths without damaging any build outputs.
function cmake {
    $pending = Get-Content -LiteralPath $file -Raw | ConvertFrom-Json
    if ($pending.Status -ne 'Running' -or $pending.Passed -ne 0) { throw 'Stale report during build.' }
    $global:LASTEXITCODE = $buildExit
}
function ctest { $global:LASTEXITCODE = $testExit }

try {
    Set-Content -LiteralPath $file -Value '{"Group":"all","Status":"Passed","Passed":185}'
    & $runner @arguments -Group ui | Out-Null
    $empty = Get-Content -LiteralPath $file -Raw | ConvertFrom-Json
    if ($empty.Status -ne 'NotRun' -or !$empty.RunId -or $empty.Group -ne 'ui' -or !$empty.Reason -or
        $empty.SelectedCount -ne 0 -or $empty.SelectedCalls -ne 0 -or $empty.ExecutedCalls -ne 0 -or
        $empty.Passed -ne 0 -or !$empty.Excluded.Count -or ($empty.Excluded | Where-Object { !$_.Reason })) {
        throw 'Expected explicit capability exclusions from a CLI build.'
    }
    Write-Output 'PASS unsupported UI group replaced previous success'
    $hash = (Get-FileHash -LiteralPath $file).Hash
    & $runner @arguments -Group all -ListOnly | Out-Null
    if ((Get-FileHash -LiteralPath $file).Hash -ne $hash) { throw 'Listing changed a report.' }
    Write-Output 'PASS listing left report unchanged'

    $previousId = $empty.RunId
    foreach ($scenario in 'build','execution','success') {
        $buildExit = [int]($scenario -eq 'build')
        $testExit = [int]($scenario -eq 'execution')
        $threw = $false
        try { & $runner @arguments -Group smoke | Out-Null } catch { $threw = $true }
        $report = Get-Content -LiteralPath $file -Raw | ConvertFrom-Json
        $expected = if ($scenario -eq 'success') { 'Passed' } else { 'Failed' }
        if ($threw -ne ($expected -eq 'Failed') -or $report.Status -ne $expected -or !$report.Config -or
            !$report.RunId -or $report.RunId -eq $previousId -or $report.SelectedCalls -ne 1 -or
            $report.ExecutedCalls -ne (1 - $buildExit) -or $report.Failed -ne $testExit -or
            $report.Passed -ne [int](!$threw) -or $report.Built.Count -ne (1 - $buildExit) -or
            ($buildExit -and $report.Reason -notlike 'Build failed*')) {
            throw "Unexpected $scenario report: $(Get-Content -LiteralPath $file -Raw)"
        }
        $previousId = $report.RunId
        Write-Output "PASS $scenario ($expected, calls=$($report.ExecutedCalls))"
    }
} finally {
    if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file }
}
