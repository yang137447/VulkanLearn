param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/sponza-baseline'
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$scenePath = 'Maps/SC_surfel_sponza/SC_surfel_sponza.json'
$scene = Get-Content (Join-Path $resources $scenePath) -Raw | ConvertFrom-Json
if ($scene.surfelGi -ne $false) { throw 'The baseline must have Surfel GI explicitly disabled' }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$shot = "sponza_baseline_${stamp}.bmp"
$stdout = Join-Path $output 'baseline.stdout.log'
$stderr = Join-Path $output 'baseline.stderr.log'
$arguments = @('--initial-scene', $scenePath, '--worker-thread-count', '2',
    '--no-dev-ui', '--no-validation', '--gpu-stats', '--frame-limit', '60',
    '--exit-after-frames', '240', '--console-command-delay', '200',
    '--console-command', """screenshot $shot""")
$savedTiming = $env:VL_GPU_TIMING_RAW
try {
    $env:VL_GPU_TIMING_RAW = '1'
    $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
        -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    if (!$process.WaitForExit(120000)) {
        Stop-Process -Id $process.Id
        throw 'Sponza baseline timed out'
    }
}
finally {
    $env:VL_GPU_TIMING_RAW = $savedTiming
}

$log = Get-Content $stdout -Raw
$errors = Get-Content $stderr -Raw
if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
    $log -notmatch "Screenshot saved:[^\r\n]*$([regex]::Escape($shot))" -or
    "$log`n$errors" -match '\[Diagnostics\]\[Error\]|\[SurfelGi\]|Validation Error|VUID-') {
    throw "Sponza baseline failed. See $stdout and $stderr"
}

$firstFrame = 60
$lastFrame = 179
$timings = @(foreach ($line in Get-Content $stdout) {
    if (!$line.StartsWith('[GPU_RAW] ')) { continue }
    $sample = $line.Substring(10) | ConvertFrom-Json
    if ($sample.worldGeneration -eq 1 -and $sample.renderFrame -ge $firstFrame -and
        $sample.renderFrame -le $lastFrame) { $sample }
})
if ($timings.Count -ne ($lastFrame - $firstFrame + 1) -or
    @($timings.renderFrame | Sort-Object -Unique).Count -ne $timings.Count) {
    throw 'The baseline does not have one GPU timing per steady-state frame'
}

$passes = [ordered]@{}
foreach ($pass in @('geometry', 'deferredLighting')) {
    $values = @(foreach ($sample in $timings) {
        $entry = $sample.passes | Where-Object name -eq $pass
        if (!$entry -or $entry.ms -le 0) { throw "Missing GPU timing for $pass" }
        [double]$entry.ms
    })
    $values = @($values | Sort-Object)
    $passes[$pass] = [ordered]@{
        mean = [Math]::Round(($values | Measure-Object -Average).Average, 4)
        p50 = $values[[int]([Math]::Ceiling($values.Count * 0.50) - 1)]
        p95 = $values[[int]([Math]::Ceiling($values.Count * 0.95) - 1)]
    }
}

Add-Type -AssemblyName System.Drawing.Common
$capture = [Drawing.Bitmap]::new((Join-Path $resources "Generated/Screenshots/$shot"))
try {
    $resolution = @($capture.Width, $capture.Height)
    $capture.Save((Join-Path $output 'sponza-baseline.png'), [Drawing.Imaging.ImageFormat]::Png)
}
finally { $capture.Dispose() }
$result = [ordered]@{
    scene = $scenePath
    resolution = $resolution
    surfelGi = $false
    workerThreads = 2
    frameLimit = 60
    sampledRenderFrames = @($firstFrame, $lastFrame)
    sampleCount = $timings.Count
    gpuPassMilliseconds = $passes
}
$result | ConvertTo-Json -Depth 4 | Tee-Object -FilePath (Join-Path $output 'baseline.json')
