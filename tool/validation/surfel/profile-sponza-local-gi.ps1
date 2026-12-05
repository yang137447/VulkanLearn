param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/sponza-local-gi'
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$variantPath = 'Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json'
$control = Get-Content (Join-Path $resources 'Maps/SC_surfel_sponza/SC_surfel_sponza.json') -Raw | ConvertFrom-Json
$variant = Get-Content (Join-Path $resources $variantPath) -Raw | ConvertFrom-Json
if (!$variant.surfelGi -or !$variant.surfelGiProxy -or
    (ConvertTo-Json -InputObject $control.objects -Depth 15 -Compress) -ne
    (ConvertTo-Json -InputObject $variant.objects -Depth 15 -Compress)) {
    throw 'Sponza GI variant must reuse the control draw objects, lights and camera'
}

$stdout = Join-Path $output 'profile.stdout.log'
$stderr = Join-Path $output 'profile.stderr.log'
$arguments = @('--initial-scene', $variantPath, '--worker-thread-count', '2',
    '--no-dev-ui', '--no-validation', '--gpu-stats', '--frame-limit', '60', '--exit-after-frames', '450')
$savedTiming = $env:VL_GPU_TIMING_RAW
$savedFirstDelay = $env:VULKANLEARN_SURFEL_TEST_DELAY_MS
$savedSecondDelay = $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS
try {
    $env:VL_GPU_TIMING_RAW = '1'
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '2200'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '4000'
    $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
        -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    if (!$process.WaitForExit(150000)) {
        Stop-Process -Id $process.Id
        throw 'Sponza local GI profile timed out'
    }
}
finally {
    $env:VL_GPU_TIMING_RAW = $savedTiming
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = $savedFirstDelay
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = $savedSecondDelay
}

$log = Get-Content $stdout -Raw
$errors = Get-Content $stderr -Raw
if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
    "$log`n$errors" -match '\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-') {
    throw "Sponza local GI profile failed. See $stdout and $stderr"
}
$publications = [regex]::Matches($log, 'state=published block=([01]) completedEpoch=(\d+) elapsedMs=(\d+)')
if ($publications.Count -ne 2 -or $publications[0].Groups[1].Value -eq $publications[1].Groups[1].Value) {
    throw 'Expected exactly two distinct block publications'
}
$publishedEpochs = @($publications | ForEach-Object { [int]$_.Groups[2].Value })
$uploads = [regex]::Matches($log, 'state=upload block=([01]) bytes=(\d+) epoch=(\d+)')
$firstUpload = @{}
$lastEpoch = 0
$totalBytes = 0
foreach ($upload in $uploads) {
    $block = $upload.Groups[1].Value
    $bytes = [int]$upload.Groups[2].Value
    $epoch = [int]$upload.Groups[3].Value
    if ($bytes -le 0 -or $bytes -gt 65536 -or $epoch -le $lastEpoch) {
        throw 'Bounded single-slot upload budget violated'
    }
    if (!$firstUpload.ContainsKey($block)) { $firstUpload[$block] = $epoch }
    $lastEpoch = $epoch
    $totalBytes += $bytes
}
if ($firstUpload.Count -ne 2) { throw 'Missing upload slices' }

$firstCopy = $firstUpload[$publications[0].Groups[1].Value]
$secondCopy = $firstUpload[$publications[1].Groups[1].Value]
$timings = @(foreach ($line in Get-Content $stdout) {
    if (!$line.StartsWith('[GPU_RAW] ')) { continue }
    $sample = $line.Substring(10) | ConvertFrom-Json
    if ($sample.worldGeneration -eq 1 -and $sample.renderFrame -ge 12) { $sample }
})
$phases = [ordered]@{
    noGI = @($timings | Where-Object submitEpoch -lt $firstCopy)
    oneBlock = @($timings | Where-Object { $_.submitEpoch -gt ($publishedEpochs[0] + 6) -and $_.submitEpoch -lt $secondCopy })
    bothBlocks = @($timings | Where-Object submitEpoch -gt ($publishedEpochs[1] + 6))
}
$results = [ordered]@{}
foreach ($phase in $phases.Keys) {
    $samples = @($phases[$phase] | Select-Object -Last 60)
    if ($samples.Count -lt 30) { throw "Not enough stable GPU samples for $phase" }
    $passes = [ordered]@{}
    foreach ($pass in @('geometry', 'deferredLighting')) {
        $values = @(foreach ($sample in $samples) {
            $entry = $sample.passes | Where-Object name -eq $pass
            if (!$entry -or $entry.ms -le 0) { throw "Missing GPU timing for $pass" }
            [double]$entry.ms
        })
        $values = @($values | Sort-Object)
        $passes[$pass] = [ordered]@{
            p50 = $values[[int]([Math]::Ceiling($values.Count * 0.50) - 1)]
            p95 = $values[[int]([Math]::Ceiling($values.Count * 0.95) - 1)]
        }
    }
    $results[$phase] = [ordered]@{ sampleCount = $samples.Count; gpuPassMs = $passes }
}
[ordered]@{
    scene = $variantPath
    publicationEpochs = $publishedEpochs
    totalUploadBytes = $totalBytes
    uploadSlices = $uploads.Count
    phases = $results
} | ConvertTo-Json -Depth 6 | Tee-Object -FilePath (Join-Path $output 'profile.json')
