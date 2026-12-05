param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/sponza-query-cost',
    [switch]$CompareDepthMoments,
    [switch]$CompareHybrid,
    [switch]$CompareScenePolicy
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$scene = 'Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json'
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$sceneJson = Get-Content (Join-Path $resources $scene) -Raw | ConvertFrom-Json -AsHashtable
$authoredVisibility = $sceneJson.surfelGiVisibility
$phases = [ordered]@{ full = 96; noSegments = 97; cellOnly = 98 }
if (@($CompareDepthMoments, $CompareHybrid, $CompareScenePolicy | Where-Object { $_ }).Count -gt 1) {
    throw 'Select one visibility comparison'
}
if ($CompareDepthMoments) { $phases = [ordered]@{ full = 96; depthMoments = 99 } }
if ($CompareHybrid) { $phases = [ordered]@{ full = 96; hybrid = 110 } }
$exactPolicyScene = $scene
if ($CompareScenePolicy) {
    if ($authoredVisibility -ne 'hybrid') { throw 'The Sponza GI scene must author hybrid visibility' }
    $phases = [ordered]@{ full = 0; hybrid = 0 }
    $exactPolicyScene = 'Generated/Validation/SurfelCameraPath/QA_sponza_exact_policy.json'
    $exactPath = Join-Path $resources $exactPolicyScene
    New-Item -ItemType Directory -Force (Split-Path $exactPath -Parent) | Out-Null
    $sceneJson.surfelGiVisibility = 'exact'
    $sceneJson | ConvertTo-Json -Depth 16 | Set-Content -LiteralPath $exactPath -Encoding utf8
}
$payloadField = if ($CompareDepthMoments) { ' depthMoments=4x4' }
    elseif ($CompareHybrid -or $authoredVisibility -eq 'hybrid') { ' clearance=4' }
    else { '' }
$results = [ordered]@{}
$savedTiming = $env:VL_GPU_TIMING_RAW
$savedDelay = $env:VULKANLEARN_SURFEL_TEST_DELAY_MS
$savedSecondDelay = $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS
$savedMoments = $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS
$savedClearance = $env:VULKANLEARN_SURFEL_TEST_CLEARANCE
try {
    $env:VL_GPU_TIMING_RAW = '1'
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS = if ($CompareDepthMoments) { '1' } else { '0' }
    $env:VULKANLEARN_SURFEL_TEST_CLEARANCE = if ($CompareHybrid -or $CompareScenePolicy) { '1' } else { '0' }
    foreach ($phase in $phases.Keys) {
        $mode = $phases[$phase]
        $stdout = Join-Path $output "$phase.stdout.log"
        $stderr = Join-Path $output "$phase.stderr.log"
        $phaseScene = if ($phase -eq 'full') { $exactPolicyScene } else { $scene }
        $arguments = @('--initial-scene', $phaseScene, '--worker-thread-count', '2', '--no-dev-ui',
            '--no-validation', '--gpu-stats', '--frame-limit', '60', '--exit-after-frames', '150',
            '--console-command-delay', '28', '--console-command', """debugview $mode""")
        $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
            -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        if (!$process.WaitForExit(120000)) {
            Stop-Process -Id $process.Id
            throw "Sponza query profile $phase timed out"
        }
        $log = Get-Content $stdout -Raw
        $errors = Get-Content $stderr -Raw
        $publications = [regex]::Matches($log, 'state=published block=([01]) completedEpoch=(\d+)')
        if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
            $log -notmatch "Debug view mode set to $mode\b" -or $publications.Count -ne 2 -or
            $publications[0].Groups[1].Value -eq $publications[1].Groups[1].Value -or
            "$log`n$errors" -match '\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-') {
            throw "Sponza query profile $phase failed. See $stdout and $stderr"
        }
        $bakes = [regex]::Matches($log, "state=baked block=[01] bytes=(\d+)$payloadField(?=\r*$)",
            [Text.RegularExpressions.RegexOptions]::Multiline)
        if ($bakes.Count -ne 2) {
            throw "Sponza query profile $phase did not bake the requested payload"
        }
        if ($CompareScenePolicy -and
            (($log -match 'state=visibility default=hybrid') -ne ($phase -eq 'hybrid'))) {
            throw "Sponza query profile $phase did not select the requested normal policy"
        }
        $lastPublication = [int]$publications[1].Groups[2].Value
        $samples = @(foreach ($line in Get-Content $stdout) {
            if (!$line.StartsWith('[GPU_RAW] ')) { continue }
            $sample = $line.Substring(10) | ConvertFrom-Json
            if ($sample.worldGeneration -eq 1 -and $sample.renderFrame -ge 60 -and
                $sample.renderFrame -lt 120 -and $sample.submitEpoch -gt ($lastPublication + 6)) { $sample }
        })
        if ($samples.Count -ne 60 -or @($samples.renderFrame | Sort-Object -Unique).Count -ne 60) {
            throw "Sponza phase $phase needs all 60 settled frames"
        }
        $passes = [ordered]@{}
        foreach ($pass in @('geometry', 'deferredLighting')) {
            $values = @(foreach ($sample in $samples) {
                $entry = $sample.passes | Where-Object name -eq $pass
                if (!$entry -or $entry.ms -le 0) { throw "Missing GPU timing for $pass" }
                [double]$entry.ms
            })
            $values = @($values | Sort-Object)
            $passes[$pass] = [ordered]@{ p50 = $values[29]; p95 = $values[56] }
        }
        $results[$phase] = [ordered]@{
            mode = $mode
            sampleCount = $samples.Count
            packedBytes = ($bakes | ForEach-Object { [int]$_.Groups[1].Value } | Measure-Object -Sum).Sum
            gpuPassMs = $passes
        }
        Write-Host "$phase deferredLighting P50/P95: $($passes.deferredLighting.p50) / $($passes.deferredLighting.p95) ms"
    }
}
finally {
    $env:VL_GPU_TIMING_RAW = $savedTiming
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = $savedDelay
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = $savedSecondDelay
    $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS = $savedMoments
    $env:VULKANLEARN_SURFEL_TEST_CLEARANCE = $savedClearance
}

$full = $results.full.gpuPassMs.deferredLighting
if ($CompareDepthMoments) {
    $moments = $results.depthMoments.gpuPassMs.deferredLighting
    $deltas = [ordered]@{ depthMomentsVsExactP50 = [Math]::Round($moments.p50 - $full.p50, 6) }
}
elseif ($CompareHybrid -or $CompareScenePolicy) {
    $hybrid = $results.hybrid.gpuPassMs.deferredLighting
    $deltas = [ordered]@{ hybridVsExactP50 = [Math]::Round($hybrid.p50 - $full.p50, 6) }
}
else {
    $lookup = $results.cellOnly.gpuPassMs.deferredLighting
    $candidates = $results.noSegments.gpuPassMs.deferredLighting
    $deltas = [ordered]@{
        candidatesAndAccumulationP50 = [Math]::Round($candidates.p50 - $lookup.p50, 6)
        interpolationSegmentsP50 = [Math]::Round($full.p50 - $candidates.p50, 6)
    }
}
[ordered]@{
    scene = $scene
    frames = @(60, 119)
    phases = $results
    approximateDeltasMs = $deltas
} | ConvertTo-Json -Depth 6 | Tee-Object -FilePath (Join-Path $output 'query-profile.json')
