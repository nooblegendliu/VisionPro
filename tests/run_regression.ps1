#Requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildDir,
    [ValidateSet('smoke','core','model','compatibility','runtime','communication','camera','storage','vision','ui','stress','hardware','all')]
    [string]$Group = 'all',
    [ValidateRange(1,1000)][int]$MigrationRounds = 1,
    [ValidateRange(1,128)][int]$Parallel = 4,
    [ValidateRange(1,1000)][int]$StressRounds = 20,
    [string]$ReportPath,
    [switch]$ListOnly
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$runId = [guid]::NewGuid()
$started = [DateTimeOffset]::UtcNow
$build = $BuildDir
$config = $null
$programs = @()
$built = @()
$catalog = @()
$cases = [Collections.Generic.List[object]]::new()
$excluded = [Collections.Generic.List[object]]::new()
$results = [Collections.Generic.List[object]]::new()
$failed = [Collections.Generic.List[string]]::new()
$passed = 0
$destination = $null
if ($ReportPath -and !$ListOnly) {
    $destination = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ReportPath)
}

function Write-RegressionReport([string]$State, [string]$Reason = '') {
    if (!$destination) { return }
    $data = [ordered]@{
        RunId=$runId; StartedUtc=$started; UpdatedUtc=[DateTimeOffset]::UtcNow; Status=$State; Reason=$Reason
        Build=$build; Config=$config; Group=$Group; Registered=$catalog.Count
        Selected=$programs; SelectedCount=$programs.Count; SelectedCalls=[int]($cases | Measure-Object Repeat -Sum).Sum
        Built=$built; Executed=@($results.Target | Where-Object { $_ } | Sort-Object -Unique)
        ExecutedCalls=$results.Count; Excluded=$excluded; Passed=$passed; Failed=$failed.Count
        QtSkipped=[int]($results | Measure-Object QtSkipped -Sum).Sum; Results=$results
    }
    $temporary = "$destination.$runId.tmp"
    try {
        [IO.File]::WriteAllText($temporary, ($data | ConvertTo-Json -Depth 6), [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($temporary, $destination, $true)
    } finally {
        if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
    }
}

# Cover setup and build errors as well as failed tests. An interrupted run
# must never leave a previous run's success visible at the selected path.
trap {
    Write-RegressionReport 'Failed' $_.Exception.Message
    throw $_
}
Write-RegressionReport 'Running'
$build = (Resolve-Path -LiteralPath $BuildDir).Path
$cache = @{}
foreach ($line in Get-Content -LiteralPath "$build/CMakeCache.txt") {
    if ($line -match '^(\w+):\w+=(.*)$') { $cache[$Matches[1]] = $Matches[2] }
}
if ($cache.CMAKE_GENERATOR -ne 'Ninja' -or $cache.BUILD_TESTING -notmatch '^(ON|TRUE|1|YES)$' -or
    (Resolve-Path -LiteralPath $cache.CMAKE_HOME_DIRECTORY).Path -ne (Split-Path $PSScriptRoot)) {
    throw 'Expected a configured VisionPro Ninja build with BUILD_TESTING=ON.'
}
$config = $cache.CMAKE_BUILD_TYPE
$cv = $cache.VISIONPRO_WITH_OPENCV -match '^(ON|TRUE|1|YES)$'
$gui = $cache.VISIONPRO_WITH_GUI -match '^(ON|TRUE|1|YES)$'
$cli = "$build/source/app/visionpro_cli.exe"
$fixture = "$build/tests/app/visionpro_device_migration_fixture.exe"
$mvs = $cache.VISIONPRO_WITH_MVS -match '^(ON|TRUE|1|YES)$'
$qt = $gui -and $cache.Qt6Test_DIR -and $cache.Qt6Test_DIR -notlike '*-NOTFOUND'
$available = @{base=$true; opencv=$cv; gui=$gui; 'gui+opencv'=($gui -and $cv); qt=$qt; 'qt+opencv'=($qt -and $cv); mvs=$mvs}
# The Windows TCP loopback executable uses its own main and does not emit Qt Test reports.
$available['win+qt+opencv'] = $IsWindows -and $qt -and $cv
$targets = [Collections.Generic.HashSet[string]]::new()
$catalog = Import-Csv -LiteralPath "$PSScriptRoot/regression_suites.csv"
$manifest = (Get-Content -LiteralPath "$build/build.ninja" -Raw).Replace('\','/')
$executables = [regex]::Matches($manifest,'(?m)^build tests/([^/ ]+/[^/: ]+)\.exe:') | ForEach-Object { $_.Groups[1].Value }
$expected = @('app/visionpro_device_migration_fixture')
foreach ($suite in $catalog) {
    if (!$available.ContainsKey($suite.Requires)) { throw "Unknown requirement $($suite.Requires)" }
    if ($available[$suite.Requires]) { $expected += "$($suite.Module)/$($suite.Target)" }
}
$delta = Compare-Object $expected @($executables)
if ($delta) { throw "Regression catalog disagrees with build.ninja: $(($delta | ForEach-Object InputObject) -join ', ')" }

function Add-RegressionCase([string]$Name, [string]$Command, [string[]]$Arguments, [int]$Repeat = 1, [switch]$QtTest, [string]$Target) {
    $cases.Add([pscustomobject]@{Name=$Name; Command=$Command; Arguments=$Arguments; Repeat=$Repeat; QtTest=$QtTest.IsPresent; Target=$Target})
}

$python = $cache._Python3_EXECUTABLE
if (!$python -or !(Test-Path -LiteralPath $python -PathType Leaf)) { $python = 'python' }
$samples = "$PSScriptRoot/../samples"
# Preserve the original focused groups when a suite also belongs to a new group.
$also = @{
    'runtime'=@('camera','camera_stream')
    'compatibility'=@('camera_stream','image_output','communication_automation')
    'model'=@('communication_automation')
    'communication'=@('camera_signal_lifecycle')
    'stress'=@('workflow_session','workflow_admission','workflow_fork_join','concurrency','workflow_signal_lifecycle','camera','camera_stream')
}
foreach ($suite in $catalog) {
    $target = $suite.Target
    $name = $target -replace '^visionpro_|_tests$',''
    if ($Group -eq 'all' -and $suite.Group -eq 'hardware') {
        $excluded.Add(@{Target=$target; Reason='hardware, explicit selection only'})
        continue
    }
    if ($Group -notin 'all',$suite.Group -and $name -notin $also[$Group]) { continue }
    if (!$available[$suite.Requires]) {
        $excluded.Add(@{Target=$target; Reason=$suite.Requires})
        continue
    }
    [void]$targets.Add($target)
    $exe = "$build/tests/$($suite.Module)/$target.exe"
    if ($suite.Group -eq 'smoke') {
        [void]$targets.Add('visionpro_cli')
        Add-RegressionCase 'smoke' 'ctest' @('--test-dir',$build,'-C',$config,'--no-tests=error','--output-on-failure') -Target $target
        continue
    }
    foreach ($mode in $suite.Modes.Split('|')) {
        if ($Group -in 'model','compatibility' -and $name -eq 'communication_automation' -and
            $mode -notin 'transfer','controller-copy') { continue }
        $repeat = 1
        if ($Group -eq 'stress') {
            if ($name -eq 'camera_stream' -and $mode -ne 'route-preflight') { continue }
            if ($mode -notin 'lifecycle','publication','atomic_admission','fork_join','bounded_admission','lease','default',
                'guarded-admission','guarded-busy','route-preflight') { continue }
            $repeat = $StressRounds
        }
        $label = "$($suite.Module).$name"
        $argsForTest = @()
        switch ($mode) {
            'default' {}
            '@cli' { $argsForTest = @($cli) }
            '@image' { $argsForTest = @("$samples/blob-analysis/parts.png") }
            '@ftp' {
                Add-RegressionCase 'image_ftp' $python @('-B',"$PSScriptRoot/infrastructure/image_ftp_test.py",$exe) -Target $target
            }
            default { $label += " $mode"; $argsForTest = @($mode) }
        }
        if ($mode -eq '@ftp') { continue }
        Add-RegressionCase $label $exe $argsForTest $repeat -QtTest:($suite.Requires -like 'qt*') -Target $target
    }
}
function Add-CliCase([string]$Name, [string[]]$Arguments, [int]$Repeat=1) {
    [void]$targets.Add('visionpro_cli')
    Add-RegressionCase $Name $python (@('-B',"$PSScriptRoot/app/$Name.py") + $Arguments) $Repeat
}
$rounds = if ($Group -eq 'stress') { $StressRounds } else { 1 }
if ($Group -in 'all','runtime','stress') {
    Add-CliCase 'solution_preflight_loopback' @($cli,'--rounds',"$rounds")
}
if ($Group -in 'all','runtime','communication','camera','stress') {
    $preflightMode = if ($cv) { 'all' } else { 'core' }
    Add-CliCase 'command_preflight_loopback' @($cli,'--rounds',"$rounds",'--mode',$preflightMode)
}
if ($cv -and $Group -in 'all','runtime','vision') {
    Add-CliCase 'image_sequence_skip' @($cli,"$samples/blob-analysis")
}
if ($cv -and $Group -in 'all','vision','runtime','communication') {
    Add-CliCase 'inspection_station_tests' @($cli,"$samples/inspection-station")
}
if ($Group -in 'all','communication') {
    [void]$targets.Add('visionpro_device_migration_fixture')
    Add-CliCase 'tcp_delimited_cli' @($cli,$fixture)
    Add-CliCase 'communication_switch_cli' @($cli,"$samples/s6-communication/solution.json",$fixture)
    Add-CliCase 'device_migration_loopback' @($cli,$fixture,"$PSScriptRoot/app/fixtures/legacy-plc.json") $MigrationRounds
    foreach ($protocol in 'tcp','plc') {
        Add-RegressionCase "communication_cli $protocol" $python @('-B',"$PSScriptRoot/app/communication_cli_tests.py",
            $protocol,$cli,"$samples/s6-communication/solution.json")
    }
}
if ($cv -and $Group -in 'all','vision') {
    foreach ($sample in 'blob-analysis','condition-detection','formatting','integer-branch','send-data') {
        Add-CliCase ($sample.Replace('-','_') + '_tests') @($cli,"$samples/$sample")
    }
}
if ($cv -and $Group -in 'all','storage') {
    [void]$targets.Add('visionpro_cli')
    foreach ($mode in 'local','package','ftp') {
        Add-RegressionCase "image_output_cli $mode" $python @('-B',"$PSScriptRoot/app/image_output_cli_tests.py",
            $mode,$cli,"$samples/blob-analysis")
    }
}
$programs = @($targets | Where-Object { $_ -like '*_tests' } | Sort-Object)
foreach ($reason in $excluded) { Write-Output "[SKIP] $($reason.Target) ($($reason.Reason))" }
Write-Output "Catalog: $($catalog.Count) / Selected programs: $($programs.Count) / Excluded: $($excluded.Count)"
if ($ListOnly) {
    $cases | Select-Object Name,Target,Repeat
    return
}
if (!$cases.Count) {
    if ($programs.Count -or !$excluded.Count) { throw 'No tests selected without an applicable capability exclusion.' }
    $reason = 'This build does not support any tests in the selected group.'
    Write-Output "[NOT RUN] $reason"
    Write-RegressionReport 'NotRun' $reason
    return
}
cmake --build $build --parallel $Parallel --target @($targets | Sort-Object) -- -k 0
if ($LASTEXITCODE) { throw "Build failed ($LASTEXITCODE)." }
$missing = @($programs | Where-Object {
    $program = $_
    $module = ($catalog | Where-Object Target -eq $program).Module
    !(Test-Path -LiteralPath "$build/tests/$module/$program.exe")
})
if ($missing.Count) { throw "Missing test programs: $missing" }

$built = $programs
$oldPath = $env:PATH
$oldPlatform = $env:QT_QPA_PLATFORM
Push-Location -LiteralPath $build
try {
    $dirs = @(Get-Content -LiteralPath "$build/tests/app/runtime-$config.txt" | Where-Object { $_ })
    $env:PATH = ($dirs + $oldPath) -join [IO.Path]::PathSeparator
    $env:QT_QPA_PLATFORM = 'offscreen'
    foreach ($case in $cases) {
        $options = $case.Arguments
        for ($round = 1; $round -le $case.Repeat; $round++) {
            $name = $case.Name
            if ($case.Repeat -gt 1) { $name += " $round/$($case.Repeat)" }
            Write-Output "[RUN] $name"
            $status = 1
            $skipCount = 0
            try {
                if ($case.QtTest) {
                    # GUI executables on Windows can redirect standard output to the debugger.
                    $report = "tests/ui/$([guid]::NewGuid()).txt"
                    try {
                        & $case.Command @options -o "$report,txt"
                        $status = $LASTEXITCODE
                        $lines = Get-Content -LiteralPath $report
                        $lines
                        $total = $lines | Where-Object { $_ -match '^Totals:' } | Select-Object -Last 1
                        if ($total -match '^Totals: \d+ passed, 0 failed, (\d+) skipped, 0 blacklisted,') {
                            $skipCount = [int]$Matches[1]
                        } else { $status = 1 }
                    } finally {
                        if (Test-Path -LiteralPath $report) { Remove-Item -LiteralPath $report }
                    }
                } else {
                    & $case.Command @options
                    $status = $LASTEXITCODE
                }
            } catch {
                Write-Output "Test execution error: $_"
                $status = 1
            }
            $results.Add([pscustomobject]@{Name=$name; Target=$case.Target; ExitCode=$status; QtSkipped=$skipCount})
            if ($status) {
                $failed.Add($name)
                Write-Output "[FAIL] $name ($status)"
            } else {
                $passed++
                Write-Output "[PASS] $name"
            }
        }
    }
} finally {
    $env:PATH = $oldPath
    $env:QT_QPA_PLATFORM = $oldPlatform
    Pop-Location
}
$executed = @($results.Target | Where-Object { $_ } | Sort-Object -Unique)
$qtSkipped = ($results | Measure-Object -Property QtSkipped -Sum).Sum
Write-Output "Programs built: $($programs.Count) / Executed: $($executed.Count) / Qt functions skipped: $qtSkipped"
Write-Output "Passed: $passed / Failed: $($failed.Count) / Excluded programs: $($excluded.Count)"
if ($failed.Count) { throw "Failed tests: $($failed -join ', ')" }
if ($executed.Count -ne $programs.Count) { throw 'Some selected tests were not executed.' }
if ($results.Count -ne ($cases | Measure-Object Repeat -Sum).Sum) { throw 'Some selected test calls were not executed.' }
Write-RegressionReport 'Passed'
