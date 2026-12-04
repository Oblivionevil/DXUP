<#
.SYNOPSIS
  Runs DXUP's benchmarks twice - once on Windows' Direct3D and once through DXUP -
  then checks coverage and compares the two.

.DESCRIPTION
  Stages artifacts\<label>\native and artifacts\<label>\dxup next to the same
  executables, runs -Repeat repetitions with the two implementations interleaved
  and the order alternated, and hands every results file to
  src\tests\bench\bench_coverage.py and, when a baseline is given,
  src\tests\bench\bench_compare.py.

  Nothing is compared across hardware: the tools refuse that, and this script
  reports their refusal rather than a verdict. A metric whose gated statistic does
  not repeat is named by both tools and does not fail the run on its own; the
  comparison fails on noise only when more than 25% of the compared metrics
  cannot be gated, which is a systemic problem rather than one flaky metric.

.EXAMPLE
  .\run_benchmarks.ps1 -Build -Group cpu -Repeat 3 -Samples 7

.EXAMPLE
  .\run_benchmarks.ps1 -Label before-rtbatching

.EXAMPLE
  .\run_benchmarks.ps1 -Label after-rtbatching -Baseline artifacts\benchmarks\before-rtbatching

.EXAMPLE
  .\run_benchmarks.ps1 -Label baseline -UpdateBaseline
#>
param(
  [switch]$Build,
  [string]$Suite = '',
  [string]$Group = '',
  [int]$Repeat = 3,
  [int]$Samples = 7,
  [string]$BuildDir = 'build',
  [string]$ArtifactDir = 'artifacts\benchmarks',
  [string]$Label = '',
  [string]$Baseline = '',
  [switch]$UpdateBaseline,
  [string]$Adapter = '',
  [switch]$NoD3d9,
  [switch]$Help
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# The variables the runs are given. Started as .\run_benchmarks.ps1 the script
# shares the caller's session, so they are put back however it ends: a game
# started from the same terminal afterwards would otherwise get DXUP's 500 ms
# trim interval and the benchmark's adapter choice.
$runEnvironmentNames = @('DXUP_BENCH_IMPL', 'DXUP_BENCH_COMMIT', 'DXUP_BENCH_BUILD', 'DXUP_TRIM_INTERVAL_MS',
  'DXUP_ADAPTER')
$savedEnvironment = @{}
foreach ($name in $runEnvironmentNames) {
  $savedEnvironment[$name] = [Environment]::GetEnvironmentVariable($name, 'Process')
}

function Restore-RunEnvironment {
  foreach ($name in $runEnvironmentNames) {
    [Environment]::SetEnvironmentVariable($name, $savedEnvironment[$name], 'Process')
  }
}

function Exit-Script {
  param([int]$Code)
  Restore-RunEnvironment
  exit $Code
}

# An abort has to be distinguishable from a failed verdict: 2 means the run
# never produced numbers worth judging, 1 means it did and they are worse.
trap {
  Write-Host ''
  Write-Host "run_benchmarks.ps1 stopped: $($_.Exception.Message)"
  Exit-Script 2
}

$repoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildRoot = Join-Path $repoRoot $BuildDir
$testBuildDir = Join-Path $buildRoot 'src\tests'
$runRoot = Join-Path $repoRoot $ArtifactDir
$benchSourceDir = Join-Path $repoRoot 'src\tests\bench'
$manifestPath = Join-Path $benchSourceDir 'bench_manifest.json'
$coverageTool = Join-Path $benchSourceDir 'bench_coverage.py'
$compareTool = Join-Path $benchSourceDir 'bench_compare.py'

# Known GPU workloads, DXUP's own benchmark excluded: a second GPU client on the
# machine moves every number here.
$gpuWorkloadPatterns = @(
  'dx11_test_app', 'dxup_test_app', 'd3d9_test_app', 'd3d8_test_app', 'dx7_test_app',
  'shader_bench', 'hots_frame_sim', '3DMark*', 'FurMark*', 'furmark*', 'Unigine*',
  'vkcube*', 'gfxbench*', 'Cinebench*', 'Blender', 'blender', 'occt*'
)

function Show-Usage {
  Write-Host 'run_benchmarks.ps1 [-Build] [-Suite <substring>] [-Group <cpu|gpu|hitch|translate|vendor>]'
  Write-Host '                   [-Repeat 3] [-Samples 7] [-BuildDir build]'
  Write-Host '                   [-ArtifactDir artifacts\benchmarks] [-Label <name>]'
  Write-Host '                   [-Baseline <dir>] [-UpdateBaseline] [-Adapter <name>] [-NoD3d9]'
  Write-Host ''
  Write-Host 'Stages the benchmark executables next to Windows'' and DXUP''s Direct3D DLLs,'
  Write-Host 'runs them interleaved, then checks coverage and (with -Baseline) the comparison.'
  Write-Host ''
  Write-Host '  -Build            run ninja -C <BuildDir> first and stop when it fails'
  Write-Host '  -Suite            only suites whose name contains this substring'
  Write-Host '  -Group            only this group (a group the executable does not own is skipped)'
  Write-Host '  -Repeat           repetitions per implementation, order alternated (default 3)'
  Write-Host '  -Samples          timed samples per metric, at least 5 (default 7)'
  Write-Host '  -Label            artifact subdirectory name (default: a timestamp)'
  Write-Host '  -Baseline         results directory to compare against'
  Write-Host '  -UpdateBaseline   replace the baseline with this run, then stop'
  Write-Host '  -Adapter          DXUP_ADAPTER for the DXUP runs (part of an adapter name, or warp)'
  Write-Host '  -NoD3d9           skip dxup_bench_d3d9.exe, the translate group'
  Write-Host ''
  Write-Host 'Exit codes: 0 every run and every verdict passed, 1 a verdict failed,'
  Write-Host '2 a run aborted or the tools could not be run.'
  Write-Host ''
  Write-Host 'This script keeps 0/1/2; the comparison tool also returns 3 for a run that is'
  Write-Host 'too noisy to gate as a set, and the summary names which outcome it gave:'
  Write-Host '  FAIL        a regression was found (exit 1).'
  Write-Host '  UNUSABLE    the data support no verdict: another GPU, driver, processor,'
  Write-Host '              build or commit, or a changed metric policy (exit 2).'
  Write-Host '  UNGATEABLE  no regression, but more than 25% of the compared metrics could'
  Write-Host '              not be gated; one flaky metric does not fail the run.'
  Write-Host ''
  Write-Host 'A manifest entry may state its own noisePct; entries that do not are held to'
  Write-Host '10%, and the tools name every id they could not gate.'
}

function Assert-CleanLabel {
  param(
    [string]$Name,
    [switch]$MakeBaseline
  )

  if ($Name -eq 'baseline' -and -not $MakeBaseline) {
    # artifacts\benchmarks\baseline is the default baseline directory: a plain
    # run labelled the same would be replaced as the baseline on the next
    # update. With -UpdateBaseline the label *is* the destination, which is what
    # the examples document, so it is allowed.
    throw "-Label '$Name' is the default baseline directory. Add -UpdateBaseline to record this run as the baseline, or choose another label."
  }
  if ($Name -match '[\\/:*?"<>|]') {
    throw "-Label '$Name' contains a character a directory name cannot carry."
  }
}

function Invoke-Build {
  Write-Host "==> Building DXUP (ninja -C $BuildDir)"
  Push-Location $repoRoot
  try {
    & ninja -C $BuildDir
    if ($LASTEXITCODE -ne 0) {
      throw "Build failed with exit code $LASTEXITCODE."
    }
  }
  finally {
    Pop-Location
  }
}

function Get-Field {
  param(
    $Record,
    [string]$Name
  )

  # StrictMode turns a missing property into a terminating error, and notes,
  # options and older result files do not all carry every field.
  if ($null -eq $Record) {
    return $null
  }
  $property = $Record.PSObject.Properties[$Name]
  if ($null -eq $property) {
    return $null
  }
  return $property.Value
}

function Get-BuildType {
  param([string]$Path)

  # The build type a number was recorded with decides whether it is comparable:
  # a debug build and a release build of the same code are not.
  $optionsPath = Join-Path $Path 'meson-info\intro-buildoptions.json'
  if (-not (Test-Path $optionsPath)) {
    return 'unknown'
  }
  $options = Get-Content -LiteralPath $optionsPath -Raw | ConvertFrom-Json
  foreach ($option in @($options)) {
    if ((Get-Field $option 'name') -eq 'buildtype') {
      return ([string](Get-Field $option 'value'))
    }
  }
  return 'unknown'
}

function Get-Commit {
  Push-Location $repoRoot
  # Windows PowerShell turns a native program's redirected stderr into a
  # terminating error under 'Stop': outside a repository that would abort the
  # run instead of warning.
  $previousPreference = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    $commit = & git rev-parse --short HEAD 2>$null
    if ($LASTEXITCODE -ne 0) {
      Write-Warning 'git rev-parse --short HEAD failed: the results will name the commit "unknown".'
      return 'unknown'
    }
    return ([string]$commit).Trim()
  }
  finally {
    $ErrorActionPreference = $previousPreference
    Pop-Location
  }
}

function Reset-Directory {
  param([string]$Path)

  if (Test-Path $Path) {
    Remove-Item $Path -Recurse -Force
  }
  New-Item -ItemType Directory -Path $Path | Out-Null
}

function Copy-OptionalFile {
  param(
    [string]$Source,
    [string]$Destination
  )

  if (Test-Path $Source) {
    Copy-Item -LiteralPath $Source -Destination $Destination
    return $true
  }
  return $false
}

function Stage-RunDirectory {
  param(
    [string]$Directory,
    [string]$Impl
  )

  Reset-Directory -Path $Directory
  Copy-Item -LiteralPath (Join-Path $testBuildDir 'dxup_bench.exe') -Destination $Directory
  if (-not $NoD3d9) {
    Copy-Item -LiteralPath (Join-Path $testBuildDir 'dxup_bench_d3d9.exe') -Destination $Directory
  }
  if ($Impl -ne 'dxup') {
    return
  }

  $wrappers = @(
    'src\d3d11\d3d11.dll',
    'src\d3d11\dxgi.dll',
    'src\d3d9\d3d9.dll',
    'src\d3d8\d3d8.dll',
    'src\ddraw\ddraw.dll'
  )
  foreach ($relative in $wrappers) {
    if (Copy-OptionalFile -Source (Join-Path $buildRoot $relative) -Destination $Directory) {
      continue
    }
    Write-Host "    note: $relative is not in the build, not staged"
  }
  if (-not (Test-Path (Join-Path $Directory 'd3d11.dll')) -and
      -not (Test-Path (Join-Path $Directory 'dxgi.dll'))) {
    # Without either, dxup_bench.exe loads Windows' Direct3D 11 and the "dxup"
    # run would be a second native run compared against itself.
    throw "No DXUP wrapper was staged into ${Directory}: the dxup run would load Windows' Direct3D 11. Build src\d3d11 first."
  }
  if (-not $NoD3d9 -and -not (Test-Path (Join-Path $Directory 'd3d9.dll'))) {
    # dxup_bench_d3d9.exe resolves d3d9.dll beside itself first, so a missing
    # wrapper is not a skipped suite: the executable loads Windows' d3d9.dll and
    # records native numbers under DXUP_BENCH_IMPL=dxup. The translate group is
    # behind enable_ddraw (meson_options.txt), so that is the option to check.
    throw "d3d9.dll was not staged into ${Directory}. A Direct3D 9 run there would measure Windows' runtime and be labelled dxup. Build with -Denable_ddraw=true (meson_options.txt) or pass -NoD3d9."
  }
  if (-not $NoD3d9 -and -not (Test-Path (Join-Path $Directory 'd3d8.dll'))) {
    # The translate group's d3d8 area (translate.d3d8_fvf) goes through
    # d3d8.dll onto Direct3D 11: without it that metric cannot be measured and
    # the coverage check would report a gap after every run. A -Suite filter may
    # exclude the d3d8 suites, and only the filter can say, so it downgrades the
    # error to a note.
    if ([string]::IsNullOrEmpty($Suite)) {
      throw "d3d8.dll was not staged into ${Directory}, and the translate group needs it for translate.d3d8_fvf. Build with -Denable_ddraw=true (meson_options.txt) or pass -NoD3d9."
    }
    Write-Host '    note: d3d8.dll is not staged; the d3d8 translate suites will skip'
  }
}

function Set-RunEnvironment {
  param(
    [string]$Impl,
    [string]$Commit,
    [string]$BuildType,
    [string]$Adapter
  )

  $env:DXUP_BENCH_IMPL = $Impl
  $env:DXUP_BENCH_COMMIT = $Commit
  $env:DXUP_BENCH_BUILD = $BuildType
  # DXUP reads this through std::getenv, which on MSVC is the CRT's copy, taken
  # when d3d11.dll initialised - before the benchmark's main runs. Setting it in
  # the process' own environment is therefore the only way it takes effect, and a
  # suite that set it at runtime would only be lying to itself. Only the DXUP run
  # is given a short interval: it makes the allocator trim land inside the frame
  # series, which is the stutter source the residency suite exists to measure.
  if ($Impl -eq 'dxup') {
    $env:DXUP_TRIM_INTERVAL_MS = '500'
  }
  elseif (Test-Path Env:DXUP_TRIM_INTERVAL_MS) {
    Remove-Item Env:DXUP_TRIM_INTERVAL_MS
  }
  if ([string]::IsNullOrEmpty($Adapter)) {
    if (Test-Path Env:DXUP_ADAPTER) {
      Remove-Item Env:DXUP_ADAPTER
    }
  }
  else {
    $env:DXUP_ADAPTER = $Adapter
  }
}

function Get-MetricLineCount {
  param([string]$Path)

  if (-not (Test-Path $Path)) {
    return 0
  }
  return @(Select-String -LiteralPath $Path -Pattern '"kind"\s*:\s*"metric"').Count
}

function Get-LogTail {
  param(
    [string]$Path,
    [int]$Lines = 12
  )

  if (-not (Test-Path $Path)) {
    return '(no log was written)'
  }
  return (@(Get-Content -LiteralPath $Path -Tail $Lines) -join [Environment]::NewLine)
}

function Invoke-BenchmarkExecutable {
  param(
    [string]$Impl,
    [string]$RunDirectory,
    [string]$Executable,
    [string]$LogPath,
    [int]$Repetition,
    [string[]]$Arguments
  )

  $exePath = Join-Path $RunDirectory $Executable
  $resultsPath = Join-Path $RunDirectory "results-$Repetition.jsonl"
  $before = Get-MetricLineCount -Path $resultsPath

  Write-Host "==> $Impl repetition $Repetition`: $Executable"
  # Windows PowerShell turns a native program's stderr into a terminating error
  # under 'Stop', which would abort before the exit code could be read. The
  # diagnostics belong in the log; the exit code and the metric lines decide.
  $previousPreference = $ErrorActionPreference
  $ErrorActionPreference = 'Continue'
  try {
    & $exePath @Arguments 2>&1 |
      ForEach-Object {
        # A native program's stderr arrives as an ErrorRecord; the log wants its
        # message, not PowerShell's framing of it.
        if ($_ -is [System.Management.Automation.ErrorRecord]) {
          $_.Exception.Message
        }
        else {
          $_
        }
      } |
      Out-File -FilePath $LogPath -Encoding utf8
    $exitCode = $LASTEXITCODE
  }
  finally {
    $ErrorActionPreference = $previousPreference
  }
  $after = Get-MetricLineCount -Path $resultsPath

  if ($exitCode -ne 0) {
    $tail = Get-LogTail -Path $LogPath
    throw "$Executable ($Impl, repetition $Repetition) exited with code $exitCode. Log: $LogPath`n$tail"
  }
  return ($after - $before)
}

function Get-GpuWorkloadProcesses {
  $running = @()
  $processes = @()
  try {
    $processes = @(Get-Process -ErrorAction Stop)
  }
  catch {
    return $running
  }
  foreach ($process in $processes) {
    if ($process.ProcessName -like 'dxup_bench*') {
      continue
    }
    foreach ($pattern in $gpuWorkloadPatterns) {
      if ($process.ProcessName -like $pattern) {
        $running += $process.ProcessName
        break
      }
    }
  }
  return $running
}

function Get-MetricRecords {
  param([string[]]$Paths)

  $records = @()
  foreach ($path in $Paths) {
    foreach ($line in @(Get-Content -LiteralPath $path)) {
      if ([string]::IsNullOrWhiteSpace($line)) {
        continue
      }
      $record = $line | ConvertFrom-Json
      if ((Get-Field $record 'kind') -ne 'metric') {
        continue
      }
      $records += $record
    }
  }
  return $records
}

function Get-SpreadValues {
  param($Records)

  $values = New-Object System.Collections.Generic.List[double]
  foreach ($record in $Records) {
    $spread = Get-Field $record 'spreadPct'
    if ($null -ne $spread) {
      $values.Add([double]$spread)
    }
  }
  return $values
}

function Get-ManifestGroupIds {
  param([string]$Path, [string]$Group)

  $manifest = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
  $ids = @()
  foreach ($entry in @(Get-Field $manifest 'groups')) {
    if ([string](Get-Field $entry 'group') -ne $Group) {
      continue
    }
    foreach ($area in @(Get-Field $entry 'areas')) {
      foreach ($id in @(Get-Field $area 'metrics')) {
        $ids += [string]$id
      }
    }
  }
  return $ids
}

function Get-RecordedIds {
  param([string[]]$Paths)

  $seen = @{}
  $ids = @()
  foreach ($record in @(Get-MetricRecords -Paths $Paths)) {
    $id = [string](Get-Field $record 'id')
    if (-not [string]::IsNullOrEmpty($id) -and -not $seen.ContainsKey($id)) {
      $seen[$id] = $true
      $ids += $id
    }
  }
  return $ids
}

function Get-SideCommit {
  param([string[]]$Paths)

  $commits = @{}
  foreach ($path in $Paths) {
    foreach ($line in @(Get-Content -LiteralPath $path)) {
      if ([string]::IsNullOrWhiteSpace($line)) {
        continue
      }
      $record = $line | ConvertFrom-Json
      if ((Get-Field $record 'kind') -ne 'run') {
        continue
      }
      $value = [string](Get-Field $record 'commit')
      if (-not [string]::IsNullOrEmpty($value)) {
        $commits[$value] = $true
      }
    }
  }
  return (@($commits.Keys) -join ',')
}

function Get-MedianValue {
  param([System.Collections.Generic.List[double]]$Values)

  if ($Values.Count -eq 0) {
    return $null
  }
  $sorted = @($Values | Sort-Object)
  $middle = [int][Math]::Floor($sorted.Count / 2)
  if ($sorted.Count % 2 -eq 1) {
    return [double]$sorted[$middle]
  }
  return ([double]$sorted[$middle - 1] + [double]$sorted[$middle]) / 2.0
}

if ($Help) {
  Show-Usage
  exit 0
}

if ($Repeat -lt 1) {
  throw "-Repeat must be at least 1 (got $Repeat)."
}
if ($Samples -lt 5) {
  # bench_common.h: a metric needs at least five timed samples, and a median of
  # fewer hides the outliers the comparison gates on.
  throw "-Samples must be at least 5 (got $Samples)."
}
if (-not [string]::IsNullOrEmpty($Group)) {
  $allowedGroups = @('cpu', 'gpu', 'hitch', 'translate', 'vendor')
  if ($allowedGroups -notcontains $Group) {
    throw "-Group '$Group' is not one of: $($allowedGroups -join ', ')."
  }
  if ($Group -eq 'translate' -and $NoD3d9) {
    # The translate group lives in dxup_bench_d3d9.exe, which -NoD3d9 excludes:
    # the pair would run nothing and report a pass.
    throw '-Group translate needs dxup_bench_d3d9.exe; drop -NoD3d9 to run the translate group.'
  }
}
if ($UpdateBaseline -and [string]::IsNullOrEmpty($Baseline)) {
  $baselineDirectory = Join-Path $runRoot 'baseline'
}
elseif (-not [string]::IsNullOrEmpty($Baseline)) {
  if ([System.IO.Path]::IsPathRooted($Baseline)) {
    $baselineDirectory = $Baseline
  }
  else {
    $baselineDirectory = Join-Path $repoRoot $Baseline
  }
}
else {
  $baselineDirectory = ''
}

if ([string]::IsNullOrEmpty($Label)) {
  $Label = Get-Date -Format 'yyyyMMdd-HHmmss'
}
Assert-CleanLabel -Name $Label -MakeBaseline:$UpdateBaseline
$labelDirectory = Join-Path $runRoot $Label
# -Label baseline -UpdateBaseline names the baseline as the run directory:
# staging there would delete the old baseline before the run could fail, so the
# run goes to a directory of its own and is copied over only once it passed.
if ($UpdateBaseline -and -not [string]::IsNullOrEmpty($baselineDirectory) -and
    [System.IO.Path]::GetFullPath($baselineDirectory) -eq [System.IO.Path]::GetFullPath($labelDirectory)) {
  $labelDirectory = Join-Path $runRoot ('baseline-run-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}

if ($Build) {
  Invoke-Build
}

foreach ($required in @(
    (Join-Path $testBuildDir 'dxup_bench.exe'),
    (Join-Path $benchSourceDir 'bench_manifest.json'),
    $coverageTool,
    $compareTool)) {
  if (-not (Test-Path $required)) {
    throw "Required file not found: $required"
  }
}
if (-not $NoD3d9 -and -not (Test-Path (Join-Path $testBuildDir 'dxup_bench_d3d9.exe'))) {
  throw "Required build artifact not found: $(Join-Path $testBuildDir 'dxup_bench_d3d9.exe'). Use -NoD3d9 to run without the translate group."
}

$python = Get-Command python -ErrorAction SilentlyContinue
if ($null -eq $python) {
  # The verdict comes from the two Python tools: running the benchmarks without
  # them would produce numbers nobody checks.
  throw 'python was not found on PATH. bench_coverage.py and bench_compare.py cannot run; install Python 3.11 or later.'
}

$nativeDirectory = Join-Path $labelDirectory 'native'
$dxupDirectory = Join-Path $labelDirectory 'dxup'

$commit = Get-Commit
$buildType = Get-BuildType -Path $buildRoot
Write-Host "==> Label $Label, commit $commit, build $buildType"
Write-Host "    artifacts: $labelDirectory"

$busy = @(Get-GpuWorkloadProcesses)
if ($busy.Count -gt 0) {
  $unique = @($busy | Sort-Object -Unique) -join ', '
  Write-Warning "GPU work looks like it is running ($unique): these numbers cannot be compared with a quiet baseline."
}

if (-not (Test-Path $labelDirectory)) {
  New-Item -ItemType Directory -Path $labelDirectory | Out-Null
}
Stage-RunDirectory -Directory $nativeDirectory -Impl 'native'
Stage-RunDirectory -Directory $dxupDirectory -Impl 'dxup'

$runD3d11 = $true
$runD3d9 = -not $NoD3d9
if (-not [string]::IsNullOrEmpty($Group)) {
  # dxup_bench_d3d9.exe only owns the translate group, and dxup_bench.exe has no
  # translate suites: a group belongs to exactly one executable.
  $runD3d11 = $Group -ne 'translate'
  $runD3d9 = $runD3d9 -and ($Group -eq 'translate')
}
if (-not $runD3d9 -and -not $NoD3d9) {
  Write-Host '    note: the translate group (dxup_bench_d3d9.exe) is not run for this group or suite'
}

$resultFiles = @()
$implementations = @('native', 'dxup')

for ($rep = 1; $rep -le $Repeat; $rep++) {
  # Rotating the order spreads thermal drift and background load across the
  # implementations instead of letting one side always run on a warmer GPU. With
  # two implementations and an odd count, one side leads by exactly one
  # repetition; rotation keeps that bound for any count.
  $order = @()
  for ($step = 0; $step -lt $implementations.Count; $step++) {
    $order += $implementations[($rep - 1 + $step) % $implementations.Count]
  }
  foreach ($impl in $order) {
    if ($impl -eq 'dxup') {
      $runDirectory = $dxupDirectory
    }
    else {
      $runDirectory = $nativeDirectory
    }
    $resultsPath = Join-Path $runDirectory "results-$rep.jsonl"
    Set-RunEnvironment -Impl $impl -Commit $commit -BuildType $buildType -Adapter $Adapter
    $baseArguments = @("--out=$resultsPath", "--samples=$Samples")
    if (-not [string]::IsNullOrEmpty($Suite)) {
      $baseArguments += "--suite=$Suite"
    }

    # Each executable owns a set of suites, and a -Suite or -Group filter can
    # match one and not the other. Only the implementation whose runs all wrote
    # nothing is a dead measurement, so the totals are checked below.
    $measured = 0
    $logPaths = @()
    if ($runD3d11) {
      $d3d11Arguments = $baseArguments
      if (-not [string]::IsNullOrEmpty($Group)) {
        $d3d11Arguments += "--group=$Group"
      }
      $logPath = Join-Path $runDirectory "run-$rep.log"
      $measured += Invoke-BenchmarkExecutable -Impl $impl -RunDirectory $runDirectory `
        -Executable 'dxup_bench.exe' -LogPath $logPath -Repetition $rep -Arguments $d3d11Arguments
      $logPaths += $logPath
    }
    if ($runD3d9) {
      # The Direct3D 9 runner has no --group: it is only ever the translate group.
      $logPath = Join-Path $runDirectory "run-$rep.d3d9.log"
      $measured += Invoke-BenchmarkExecutable -Impl $impl -RunDirectory $runDirectory `
        -Executable 'dxup_bench_d3d9.exe' -LogPath $logPath -Repetition $rep -Arguments $baseArguments
      $logPaths += $logPath
    }
    if ($measured -le 0) {
      # A zero exit code with no numbers anywhere is how a dead benchmark hides.
      $tail = (Get-LogTail -Path $logPaths[0])
      throw "$impl repetition $rep wrote no metric line to $resultsPath with the current -Suite/-Group filter. Logs: $($logPaths -join ', ')`n$tail"
    }
    if (Test-Path $resultsPath) {
      $resultFiles += $resultsPath
    }
  }
}
# Both implementations append to their own results-<rep>.jsonl, one run line per
# executable in it, so the coverage tool sees every metric of the run.

$metricRecords = @(Get-MetricRecords -Paths $resultFiles)
$spreads = Get-SpreadValues -Records $metricRecords
$medianSpread = Get-MedianValue -Values $spreads
$worstSpread = $null
foreach ($spread in $spreads) {
  if ($null -eq $worstSpread -or $spread -gt $worstSpread) {
    $worstSpread = $spread
  }
}

Write-Host ''
Write-Host '==> Coverage'
$coverageArguments = @($coverageTool, '--manifest', $manifestPath, '--results')
$coverageArguments += $resultFiles
$coverageArguments += @('--require-platform', 'native', '--require-platform', 'dxup',
  '--strict', '--json', (Join-Path $labelDirectory 'coverage.json'))
& python @coverageArguments
$coverageExit = $LASTEXITCODE
$coverageVerdict = 'FAIL'
$coverageFailed = $true
$narrowed = (-not [string]::IsNullOrEmpty($Group)) -or (-not [string]::IsNullOrEmpty($Suite))
if ($coverageExit -eq 0) {
  $coverageVerdict = 'PASS'
  $coverageFailed = $false
}
elseif ($coverageExit -eq 2) {
  throw "bench_coverage.py could not read the results (exit 2). Command: python $($coverageArguments -join ' ')"
}
elseif ($narrowed) {
  # -Group and -Suite narrow the run on purpose: the ids outside them are
  # missing by request, not a dead benchmark, so they must not fail the script
  # but the gap still has to be named out loud.
  $coverageVerdict = 'INCOMPLETE (narrowed run, see the gaps above)'
  $coverageFailed = $false
}

$comparisonVerdict = 'not run (no -Baseline)'
$comparisonExitCode = 0
$comparisonFailed = $false
$comparisonRan = $false
$topWorst = @()
$baselineRefused = $false
if ($UpdateBaseline) {
  if ($coverageExit -ne 0) {
    # A run with a gap - a dead suite, or one narrowed by -Group/-Suite - is not
    # a baseline: the ids it lacks would come back as "new" instead of
    # "missing" in the next comparison, and the regression would be hidden.
    $baselineRefused = $true
    $comparisonVerdict = 'baseline NOT updated: the coverage check did not pass (see the gaps above)'
    Write-Host "    baseline: not updated, the run stays in $labelDirectory"
  }
  elseif (-not [string]::IsNullOrEmpty($baselineDirectory)) {
    $resolvedBaseline = [System.IO.Path]::GetFullPath($baselineDirectory)
    $resolvedLabel = [System.IO.Path]::GetFullPath($labelDirectory)
    if ($resolvedLabel.StartsWith($resolvedBaseline.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
      throw "The baseline directory $resolvedBaseline holds this run's directory; choose another -Baseline or -Label."
    }
    else {
      if (Test-Path $resolvedBaseline) {
        Remove-Item $resolvedBaseline -Recurse -Force
      }
      New-Item -ItemType Directory -Path $resolvedBaseline | Out-Null
      Copy-Item -Path (Join-Path $labelDirectory '*') -Destination $resolvedBaseline -Recurse -Force
      $comparisonVerdict = "baseline updated at $resolvedBaseline (this run is the new baseline)"
      Write-Host "    baseline: $resolvedBaseline (replaced by this run)"
    }
  }
}
elseif (-not [string]::IsNullOrEmpty($baselineDirectory)) {
  if (-not (Test-Path $baselineDirectory)) {
    throw "Baseline directory not found: $baselineDirectory"
  }
  Write-Host ''
  Write-Host '==> Comparison'
  $comparisonRan = $true
  $compareJson = Join-Path $labelDirectory 'compare.json'
  $compareMarkdown = Join-Path $labelDirectory 'compare.md'
  $compareArguments = @($compareTool, '--manifest', $manifestPath,
    '--baseline', $baselineDirectory, '--current', $labelDirectory,
    '--min-repetitions', [string]$Repeat,
    '--json', $compareJson, '--markdown', $compareMarkdown)
  if ($narrowed) {
    # A narrowed run cannot answer for the whole manifest: compare the ids the
    # run was for. -Group names them through the manifest; a -Suite filter can
    # only be read from what was recorded, so that is what is used.
    $onlyIds = @()
    if (-not [string]::IsNullOrEmpty($Group)) {
      $onlyIds = @(Get-ManifestGroupIds -Path $manifestPath -Group $Group)
    }
    if ($onlyIds.Count -eq 0) {
      $onlyIds = @(Get-RecordedIds -Paths $resultFiles)
    }
    if ($onlyIds.Count -eq 0) {
      throw "No metric id was recorded, so there is nothing to compare. Baseline: $baselineDirectory"
    }
    $compareArguments += @('--only') + $onlyIds
    Write-Host "    only: $($onlyIds.Count) metric id(s) from this run are compared"
  }
  $baselineCommit = Get-SideCommit -Paths (Get-ChildItem -LiteralPath $baselineDirectory -Recurse -Filter '*.jsonl' | ForEach-Object { $_.FullName })
  if (-not [string]::IsNullOrEmpty($baselineCommit) -and $baselineCommit -ne $commit) {
    # Comparing across commits is what a baseline is for; the tool wants that
    # acknowledged, and the two commits printed, so nobody compares by accident.
    $compareArguments += '--allow-commit-mismatch'
    Write-Host "    note: baseline commit $baselineCommit, current commit $commit (compared across commits)"
  }
  & python @compareArguments
  $compareExit = $LASTEXITCODE
  $comparisonExitCode = $compareExit
  $comparisonFailed = $compareExit -ne 0
  # 0 a verdict, 1 a regression, 2 data that support none, 3 too many metrics
  # ungateable to gate as a set. Only 1, 2 and 3 are verdicts; anything else is
  # the tool failing, not measuring.
  if ($compareExit -eq 0) {
    $comparisonVerdict = 'PASS'
  }
  elseif ($compareExit -eq 1 -or $compareExit -eq 2 -or $compareExit -eq 3) {
    # A run can hold a regression and unusable data and a noisy share at once;
    # the verdict is spelled out from the counts below, never from the code.
    $comparisonVerdict = "see the comparison above (exit $compareExit)"
  }
  else {
    throw "bench_compare.py failed with exit code $compareExit. Command: python $($compareArguments -join ' ')"
  }
  if (Test-Path $compareJson) {
    $payload = Get-Content -LiteralPath $compareJson -Raw | ConvertFrom-Json
    $topWorst = @(@(Get-Field $payload 'topWorst') | Where-Object { $null -ne $_ })
    if ($comparisonFailed) {
      $counts = Get-Field $payload 'counts'
      $invariantCulture = [System.Globalization.CultureInfo]::InvariantCulture
      $parts = @()
      $regressions = [int](Get-Field $counts 'REGRESSION')
      $unusableCount = [int](Get-Field $counts 'unusable')
      $missingCount = [int](Get-Field $counts 'missing')
      if ($regressions -gt 0) { $parts += "$regressions regression(s)" }
      if ($unusableCount -gt 0) { $parts += "$unusableCount unusable" }
      if ($missingCount -gt 0) { $parts += "$missingCount missing from the current run" }
      # The share is reported beside whatever else failed, and is the failure on
      # its own only when there is no regression: a run can be too noisy to gate
      # and still hold one.
      $share = [double](Get-Field $payload 'ungateablePct')
      $threshold = [double](Get-Field $payload 'maxUngateablePct')
      if ($share -gt $threshold) {
        $parts += [string]::Format($invariantCulture,
          '{0:0.0}% of the compared metrics ungateable, over the {1:0.0}% threshold',
          $share, $threshold)
      }
      if ($parts.Count -gt 0) {
        $verdictName = if ($regressions -gt 0 -or $missingCount -gt 0) { 'FAIL' }
          elseif ($unusableCount -gt 0) { 'UNUSABLE' }
          else { 'UNGATEABLE' }
        $comparisonVerdict = "$verdictName ($($parts -join ', '))"
      }
    }
  }
}

Write-Host ''
Write-Host '==> Summary'
Write-Host "label:       $Label"
Write-Host "repetitions: $Repeat with $Samples samples per metric, implementations interleaved"
Write-Host "results:     ${labelDirectory}\native\results-*.jsonl and ${labelDirectory}\dxup\results-*.jsonl"
Write-Host "logs:        ${labelDirectory}\native\run-*.log and ${labelDirectory}\dxup\run-*.log"
Write-Host "coverage:    $coverageVerdict"
Write-Host "comparison:  $comparisonVerdict"
$invariant = [System.Globalization.CultureInfo]::InvariantCulture
if ($topWorst.Count -gt 0) {
  $index = 1
  foreach ($metric in $topWorst) {
    $deltaText = '-'
    $delta = Get-Field $metric 'deltaPct'
    if ($null -ne $delta) {
      $deltaText = [string]::Format($invariant, '{0:+0.00;-0.00}', [double]$delta) + '%'
    }
    $gates = Get-Field $metric 'gates'
    $gateText = ''
    if ($null -ne $gates -and @($gates).Count -gt 0) {
      $gateText = ' [' + (@($gates) -join ', ') + ']'
    }
    Write-Host ("worst {0}:     {1} {2} {3}{4}" -f $index,
      (Get-Field $metric 'impl'), (Get-Field $metric 'id'), $deltaText, $gateText)
    $index++
  }
}
else {
  if ($comparisonRan) {
    Write-Host 'worst:       none (no metric could be compared)'
  }
  else {
    Write-Host 'worst:       none reported (no comparison ran)'
  }
}
if ($null -ne $medianSpread) {
  $medianText = [string]::Format($invariant, '{0:0.0}', $medianSpread)
  $worstText = [string]::Format($invariant, '{0:0.0}', $worstSpread)
  # Descriptive only, and deliberately not a verdict: how wide a metric's
  # distribution is says nothing about whether its gate can be read. A frame
  # series is wide by construction and repeats; coverage and the comparison name
  # the ids whose gated statistic did not repeat, and only their share decides.
  Write-Host ("noise:       median spread {0}%, worst {1}% across metric lines (distribution width; the gates read the repeatability of the statistic they compare)" -f $medianText, $worstText)
}

# 1 a failed verdict (a regression, a missing metric, a coverage gap, a run too
# noisy to gate as a set, a refused baseline update); 2 data that support no
# verdict at all (bench_compare.py's UNUSABLE) when nothing failed outright.
if ($coverageFailed -or $baselineRefused -or $comparisonExitCode -eq 1 -or $comparisonExitCode -eq 3) {
  Exit-Script 1
}
if ($comparisonExitCode -eq 2) {
  Exit-Script 2
}
Exit-Script 0
