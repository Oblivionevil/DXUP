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

  Nothing is compared across hardware or across a noisy run: the tools refuse
  that, and this script reports their refusal rather than a verdict.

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

# An abort has to be distinguishable from a failed verdict: 2 means the run
# never produced numbers worth judging, 1 means it did and they are worse.
trap {
  Write-Host ''
  Write-Host "run_benchmarks.ps1 stopped: $($_.Exception.Message)"
  exit 2
}

$repoRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildRoot = Join-Path $repoRoot $BuildDir
$testBuildDir = Join-Path $buildRoot 'src\tests'
$runRoot = Join-Path $repoRoot $ArtifactDir
$benchSourceDir = Join-Path $repoRoot 'src\tests\bench'
$manifestPath = Join-Path $benchSourceDir 'bench_manifest.json'
$coverageTool = Join-Path $benchSourceDir 'bench_coverage.py'
$compareTool = Join-Path $benchSourceDir 'bench_compare.py'

# The noise budget bench_compare.py defaults to: a run above it cannot support a
# verdict, so the run itself has to say so even when nothing is compared.
$noiseBudgetPct = 10.0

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
}

function Assert-CleanLabel {
  param([string]$Name)

  if ($Name -eq 'baseline') {
    # The default baseline directory is artifacts\benchmarks\baseline: a run
    # labelled the same would be deleted as the baseline on the next update.
    throw "-Label '$Name' collides with the default baseline directory. Choose another label."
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
  try {
    $commit = & git rev-parse --short HEAD 2>$null
    if ($LASTEXITCODE -ne 0) {
      Write-Warning 'git rev-parse --short HEAD failed: the results will name the commit "unknown".'
      return 'unknown'
    }
    return ([string]$commit).Trim()
  }
  finally {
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
  $copied = 0
  foreach ($relative in $wrappers) {
    if (Copy-OptionalFile -Source (Join-Path $buildRoot $relative) -Destination $Directory) {
      $copied++
    } else {
      Write-Host "    note: $relative is not in the build, not staged"
    }
  }
  if (-not (Test-Path (Join-Path $Directory 'd3d11.dll')) -and
      -not (Test-Path (Join-Path $Directory 'dxgi.dll'))) {
    # Without either, dxup_bench.exe loads Windows' Direct3D 11 and the "dxup"
    # run would be a second native run compared against itself.
    throw "No DXUP wrapper was staged into ${Directory}: the dxup run would load Windows' Direct3D 11. Build src\d3d11 first."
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
  if ($after -le $before) {
    # A zero exit code with no numbers is how a dead benchmark hides.
    $tail = Get-LogTail -Path $LogPath
    throw "$Executable ($Impl, repetition $Repetition) wrote no metric line to $resultsPath. Log: $LogPath`n$tail"
  }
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

function Get-MetricSpreads {
  param([string[]]$Paths)

  $values = New-Object System.Collections.Generic.List[double]
  foreach ($path in $Paths) {
    foreach ($line in @(Get-Content -LiteralPath $path)) {
      if ([string]::IsNullOrWhiteSpace($line)) {
        continue
      }
      $record = $line | ConvertFrom-Json
      if ((Get-Field $record 'kind') -ne 'metric') {
        continue
      }
      $spread = Get-Field $record 'spreadPct'
      if ($null -ne $spread) {
        $values.Add([double]$spread)
      }
    }
  }
  return $values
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
Assert-CleanLabel -Name $Label
if ($UpdateBaseline -and [System.IO.Path]::GetFullPath($baselineDirectory) -eq
    [System.IO.Path]::GetFullPath((Join-Path $runRoot $Label))) {
  throw "-UpdateBaseline would copy $Label onto itself."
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

$labelDirectory = Join-Path $runRoot $Label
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

for ($rep = 1; $rep -le $Repeat; $rep++) {
  # Alternating the order spreads thermal drift and background load across both
  # implementations instead of letting one side always run on a warmer GPU.
  if ($rep % 2 -eq 1) {
    $order = @('native', 'dxup')
  }
  else {
    $order = @('dxup', 'native')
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

    if ($runD3d11) {
      $d3d11Arguments = $baseArguments
      if (-not [string]::IsNullOrEmpty($Group)) {
        $d3d11Arguments += "--group=$Group"
      }
      $logPath = Join-Path $runDirectory "run-$rep.log"
      Invoke-BenchmarkExecutable -Impl $impl -RunDirectory $runDirectory -Executable 'dxup_bench.exe' `
        -LogPath $logPath -Repetition $rep -Arguments $d3d11Arguments
    }
    if ($runD3d9) {
      # The Direct3D 9 runner has no --group: it is only ever the translate group.
      $logPath = Join-Path $runDirectory "run-$rep.d3d9.log"
      Invoke-BenchmarkExecutable -Impl $impl -RunDirectory $runDirectory -Executable 'dxup_bench_d3d9.exe' `
        -LogPath $logPath -Repetition $rep -Arguments $baseArguments
    }
    if (Test-Path $resultsPath) {
      $resultFiles += $resultsPath
    }
  }
}
# Both implementations append to their own results-<rep>.jsonl, one run line per
# executable in it, so the coverage tool sees every metric of the run.

$spreads = Get-MetricSpreads -Paths $resultFiles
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
$comparisonFailed = $false
$comparisonRan = $false
$topWorst = @()
if ($UpdateBaseline) {
  if (-not [string]::IsNullOrEmpty($baselineDirectory)) {
    $resolvedBaseline = [System.IO.Path]::GetFullPath($baselineDirectory)
    if (Test-Path $resolvedBaseline) {
      Remove-Item $resolvedBaseline -Recurse -Force
    }
    New-Item -ItemType Directory -Path $resolvedBaseline | Out-Null
    Copy-Item -Path (Join-Path $labelDirectory '*') -Destination $resolvedBaseline -Recurse -Force
    $comparisonVerdict = "baseline updated at $resolvedBaseline (this run is the new baseline)"
    Write-Host "    baseline: $resolvedBaseline (replaced by this run)"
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
    '--json', $compareJson, '--markdown', $compareMarkdown)
  & python @compareArguments
  $compareExit = $LASTEXITCODE
  if ($compareExit -eq 0) {
    $comparisonVerdict = 'PASS'
  }
  elseif ($compareExit -eq 1) {
    $comparisonVerdict = 'FAIL (regression or missing metric)'
    $comparisonFailed = $true
  }
  elseif ($compareExit -eq 2) {
    $comparisonVerdict = 'FAIL (unusable data: another GPU, another driver or a noisy run)'
    $comparisonFailed = $true
  }
  else {
    throw "bench_compare.py failed with exit code $compareExit. Command: python $($compareArguments -join ' ')"
  }
  if (Test-Path $compareJson) {
    $payload = Get-Content -LiteralPath $compareJson -Raw | ConvertFrom-Json
    $topWorst = @(@(Get-Field $payload 'topWorst') | Where-Object { $null -ne $_ })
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
  Write-Host ("noise:       median spread {0}%, worst {1}% (budget {2}%)" -f $medianText, $worstText, $noiseBudgetPct)
  if ($medianSpread -gt $noiseBudgetPct) {
    Write-Warning "the median spread across the recorded metrics is $medianText%, above the $noiseBudgetPct% budget: this run cannot support a verdict. Re-run on a quiet machine."
  }
}

if ($coverageFailed -or $comparisonFailed) {
  exit 1
}
exit 0
