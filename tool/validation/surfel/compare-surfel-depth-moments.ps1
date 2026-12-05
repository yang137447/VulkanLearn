param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/surfel-depth-moments',
    [switch]$CompareHybrid,
    [switch]$CameraSweep
)

$ErrorActionPreference = 'Stop'
if ($CameraSweep -and !$CompareHybrid) { throw 'CameraSweep requires CompareHybrid' }
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$cases = [ordered]@{
    thin = @{
        scene = 'Maps/SC_surfel_gi_probe/SC_surfel_gi_probe.json'
        camera = 'camera pose 0 170 130 0 0 129'
        extraViews = [ordered]@{
            'wall-low' = 'camera pose -30 65 132 -17 0 124'
            'wall-oblique' = 'camera pose 70 110 165 20 0 121'
            'grid-split' = 'camera pose 9.5 105 154 9.5 0 126'
        }
    }
    door = @{
        scene = 'Maps/SC_surfel_emissive_probe/SC_surfel_emissive_probe.json'
        camera = 'camera pose 55 190 167 55 0 166'
        extraViews = [ordered]@{
            'left-jamb' = 'camera pose -44 80 166 -37 0 149'
            'right-jamb' = 'camera pose 44 80 171 39 0 149'
            'door-cross' = 'camera pose 25 95 171 -31 0 139'
        }
    }
    sponza = @{
        scene = 'Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json'
        extraViews = [ordered]@{
            'pillar-near' = 'camera pose -912 117 80 -801 44 149'
            'seam-near' = 'camera pose -648 108 25 -628 0 160'
            'seam-far' = 'camera pose -609 108 25 -627 0 160'
        }
    }
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$comparison = if ($CompareHybrid) { 'hybrid' } else { 'moments' }
$comparisonMode = if ($CompareHybrid) { 111 } else { 109 }
$payloadField = if ($CompareHybrid) { 'clearance=4' } else { 'depthMoments=4x4' }
$bakePattern = "state=baked block=[01] bytes=(\d+) $payloadField(?=\r*$)"
$verifiedViews = [ordered]@{}
$savedDepth = $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS
$savedClearance = $env:VULKANLEARN_SURFEL_TEST_CLEARANCE
$savedDelay = $env:VULKANLEARN_SURFEL_TEST_DELAY_MS
$savedSecondDelay = $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS
try {
    $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS = if ($CompareHybrid) { '0' } else { '1' }
    $env:VULKANLEARN_SURFEL_TEST_CLEARANCE = if ($CompareHybrid) { '1' } else { '0' }
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '0'
    foreach ($key in $cases.Keys) {
        $fixture = $cases[$key]
        $stdout = Join-Path $output "$key.stdout.log"
        $stderr = Join-Path $output "$key.stderr.log"
        $startFrame = 85
        $views = [ordered]@{ baseline = $fixture.camera }
        if ($CameraSweep) {
            foreach ($view in $fixture.extraViews.Keys) { $views[$view] = $fixture.extraViews[$view] }
        }
        $commands = @()
        $shots = @()
        foreach ($view in $views.Keys) {
            $label = if ($view -eq 'baseline') { $key } else { "$key-$view" }
            $exact = "depth_${label}_${stamp}_exact.bmp"
            $candidate = "depth_${label}_${stamp}_${comparison}.bmp"
            $camera = $views[$view]
            if ($camera) { $commands += $camera }
            $commands += @('debugview 91', 'camera get', 'camera get', "screenshot $exact",
                'camera get', 'camera get', 'camera get', 'camera get',
                "debugview $comparisonMode", 'camera get', 'camera get', "screenshot $candidate",
                'camera get', 'camera get', 'camera get', 'camera get')
            $shots += @{ label = $label; exact = $exact; candidate = $candidate; camera = $camera }
        }
        $endFrame = $startFrame + $commands.Count + 32
        $arguments = @('--initial-scene', $fixture.scene, '--worker-thread-count', '2',
            '--no-dev-ui', '--validation', '--frame-limit', '60', '--exit-after-frames', "$endFrame",
            '--console-command-delay', "$startFrame")
        foreach ($command in $commands) { $arguments += @('--console-command', """$command""") }
        $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
            -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        if (!$process.WaitForExit(120000)) {
            Stop-Process -Id $process.Id
            throw "Surfel depth comparison $key timed out"
        }
        $log = Get-Content $stdout -Raw
        $errors = Get-Content $stderr -Raw
        $bakes = [regex]::Matches($log, $bakePattern, [Text.RegularExpressions.RegexOptions]::Multiline)
        $published = [regex]::Matches($log, 'state=published block=([01])')
        if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
            "$log`n$errors" -match '\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-' -or
            $bakes.Count -ne 2 -or $published.Count -ne 2 -or
            $published[0].Groups[1].Value -eq $published[1].Groups[1].Value -or
            $published[1].Index -ge $log.IndexOf("Screenshot queued:")) {
            throw "Surfel depth comparison $key failed. See $stdout and $stderr"
        }
        $uploads = [regex]::Matches($log, 'state=upload block=[01] bytes=(\d+) epoch=(\d+)')
        $bytes = 0
        $lastEpoch = 0
        foreach ($upload in $uploads) {
            $slice = [int]$upload.Groups[1].Value
            $epoch = [int]$upload.Groups[2].Value
            if ($slice -le 0 -or $slice -gt 65536 -or $epoch -le $lastEpoch) {
                throw "Surfel depth comparison $key exceeded the frame upload budget"
            }
            $bytes += $slice
            $lastEpoch = $epoch
        }
        if ($bytes -ne ($bakes | ForEach-Object { [int]$_.Groups[1].Value } | Measure-Object -Sum).Sum) {
            throw "Surfel depth comparison $key did not upload its complete payload"
        }
        $cursor = $published[1].Index
        foreach ($shot in $shots) {
            $cameraOrder = if ($shot.camera) { [regex]::Escape($shot.camera) + '.*?Camera pose set:.*?' } else { '' }
            $expectedOrder = "(?s)${cameraOrder}Debug view mode set to 91\b.*?Screenshot saved:[^\r\n]*" +
                [regex]::Escape($shot.exact) + ".*?Debug view mode set to $comparisonMode\b.*?Screenshot saved:[^\r\n]*" +
                [regex]::Escape($shot.candidate)
            $capture = [regex]::new($expectedOrder).Match($log, $cursor)
            if (!$capture.Success) { throw "Unordered captures for $($shot.label)" }
            $cursor = $capture.Index + $capture.Length
            $exactFile = Join-Path $output "$($shot.label)-exact.bmp"
            $candidateFile = Join-Path $output "$($shot.label)-$comparison.bmp"
            Copy-Item -LiteralPath (Join-Path $resources "Generated/Screenshots/$($shot.exact)") -Destination $exactFile
            Copy-Item -LiteralPath (Join-Path $resources "Generated/Screenshots/$($shot.candidate)") -Destination $candidateFile
            $same = (Get-FileHash $exactFile).Hash -eq (Get-FileHash $candidateFile).Hash
            $verifiedViews[$shot.label] = @{ identical = $same; camera = $shot.camera; packedBytes = $bytes }
            if ($CompareHybrid -and !$same) { throw "Surfel hybrid differs from the exact screenshot for $($shot.label)" }
        }
        Write-Host "$key`: $bytes bytes in $($uploads.Count) bounded slices; $($shots.Count) view pair(s) verified"
    }
}
finally {
    $env:VULKANLEARN_SURFEL_TEST_DEPTH_MOMENTS = $savedDepth
    $env:VULKANLEARN_SURFEL_TEST_CLEARANCE = $savedClearance
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = $savedDelay
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = $savedSecondDelay
}

Add-Type -AssemblyName System.Drawing.Common
function Get-RedMean([string]$file, [double]$horizontal, [double]$vertical) {
    $image = [Drawing.Bitmap]::new((Join-Path $output $file))
    try {
        $centerX = [int]($image.Width * $horizontal)
        $centerY = [int]($image.Height * $vertical)
        $redSum = 0.0
        foreach ($row in ($centerY - 8)..($centerY + 8)) {
            foreach ($column in ($centerX - 8)..($centerX + 8)) {
                $redSum += $image.GetPixel($column, $row).R
            }
        }
        return [Math]::Round($redSum / 289, 3)
    }
    finally { $image.Dispose() }
}

$regions = [ordered]@{
    thinFront = @('thin', 0.5, 0.29)
    thinBehind = @('thin', 0.5, 0.5)
    doorway = @('door', 0.28, 0.5)
    solidBehind = @('door', 0.74, 0.5)
    sponzaOutsideGI = @('sponza', 0.28, 0.5)
}
$redMeans = [ordered]@{}
foreach ($region in $regions.Keys) {
    $caseName, $horizontal, $vertical = $regions[$region]
    $redMeans[$region] = [ordered]@{
        exact = Get-RedMean "$caseName-exact.bmp" $horizontal $vertical
    }
    $redMeans[$region][$comparison] = Get-RedMean "$caseName-$comparison.bmp" $horizontal $vertical
}
if ($redMeans.thinFront.exact -le 5 -or $redMeans.thinBehind.exact -gt 1 -or
    $redMeans.doorway.exact -le 5 -or $redMeans.solidBehind.exact -gt 1 -or
    $redMeans.sponzaOutsideGI.exact -gt 1 -or $redMeans.sponzaOutsideGI[$comparison] -gt 1) {
    throw 'Expected pure-GI reference regions or view isolation changed'
}
$redMeans | ConvertTo-Json -Depth 4 | Tee-Object -FilePath (Join-Path $output 'red-means.json')
$verifiedViews | ConvertTo-Json -Depth 4 | Set-Content (Join-Path $output 'views.json')
