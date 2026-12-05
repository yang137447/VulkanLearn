param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/surfel-gi-progressive'
)

$ErrorActionPreference = 'Stop'

$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$emissive = 'Maps/SC_surfel_emissive_probe/SC_surfel_emissive_probe.json'
$directional = 'Maps/SC_surfel_gi_probe/SC_surfel_gi_probe.json'
$ordinary = 'Maps/SC_screen_space_reflections/SC_screen_space_reflections.json'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$earlyShot = "surfel_async_${stamp}_early.bmp"
$partialShot = "surfel_async_${stamp}_partial.bmp"
$coverageShot = "surfel_async_${stamp}_coverage.bmp"
$lateShot = "surfel_async_${stamp}_late.bmp"
$doorShot = "surfel_async_${stamp}_door.bmp"
$directionalShot = "surfel_async_${stamp}_directional.bmp"
$floorPose = 'camera pose 0 125 66 0 0 65'
Add-Type -AssemblyName System.Drawing.Common

function Invoke-Probe([string]$label, [string]$scene, [int]$delay, [string[]]$commands, [int]$frames = 210) {
    $stdout = Join-Path $output "$label.stdout.log"
    $stderr = Join-Path $output "$label.stderr.log"
    $arguments = @('--initial-scene', $scene, '--worker-thread-count', '2', '--no-dev-ui',
        '--frame-limit', '60', '--exit-after-frames', "$frames", '--gpu-stats',
        '--console-command-delay', "$delay")
    foreach ($command in $commands) {
        $arguments += @('--console-command', """$command""")
    }
    $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
        -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
    if (!$process.WaitForExit(120000)) {
        Stop-Process -Id $process.Id
        throw "Surfel GI probe $label timed out"
    }
    $log = Get-Content $stdout -Raw
    if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
        $log -match '\[Diagnostics\]\[Error\]|state=unavailable') {
        Get-Content $stdout,$stderr -Tail 30 | Out-Host
        throw "Surfel GI probe $label failed ($($process.ExitCode))"
    }
    return $log
}

function Check-Publications([string]$log, [int]$world, [int]$minDelay = 0, [int]$count = 2) {
    $prefix = "\[SurfelGi\] world=$world revision=(?<revision>\d+)"
    $published = [regex]::Matches($log, "${prefix} state=published block=(?<block>[01]) completedEpoch=(?<epoch>\d+) elapsedMs=(?<elapsed>\d+)")
    if ($published.Count -ne $count -or [int]$published[0].Groups['elapsed'].Value -lt $minDelay) {
        throw "World $world did not publish $count block(s) after the expected delay"
    }
    $uploads = [regex]::Matches($log, "${prefix} state=upload block=(?<block>[01]) bytes=(?<bytes>\d+) epoch=(?<epoch>\d+)")
    $lastEpoch = 0
    foreach ($upload in $uploads) {
        $bytes = [int]$upload.Groups['bytes'].Value
        $epoch = [int]$upload.Groups['epoch'].Value
        if ($bytes -le 0 -or $bytes -gt 65536 -or $epoch -le $lastEpoch) {
            throw "World $world exceeded the frame upload budget or reused an epoch"
        }
        $lastEpoch = $epoch
    }
    $seen = @{}
    foreach ($publication in $published) {
        $block = $publication.Groups['block'].Value
        $revision = $publication.Groups['revision'].Value
        $baked = [regex]::Match($log, "\[SurfelGi\] world=$world revision=$revision state=baked block=$block bytes=(?<bytes>\d+)")
        $slices = @($uploads | Where-Object {
            $_.Groups['block'].Value -eq $block -and $_.Groups['revision'].Value -eq $revision
        })
        $totalBytes = ($slices | ForEach-Object { [int]$_.Groups['bytes'].Value } | Measure-Object -Sum).Sum
        $completed = [int]$publication.Groups['epoch'].Value
        $elapsed = [int]$publication.Groups['elapsed'].Value
        if ($seen.ContainsKey($block) -or !$baked.Success -or !$slices.Count -or
            $totalBytes -ne [int]$baked.Groups['bytes'].Value -or
            [int]$slices[-1].Groups['epoch'].Value -gt $completed) {
            throw "World $world block $block published without confirming every uploaded byte"
        }
        $seen[$block] = $true
        Write-Host "World $world block ${block}: $totalBytes bytes, $($slices.Count) slices, complete epoch $completed, published at $elapsed ms"
    }
    return $published
}

function Check-Screenshot([string]$log, [string]$name, [int]$after = 0, [int]$before = [int]::MaxValue) {
    $saved = [regex]::Match($log, "Screenshot saved:[^\r\n]*$([regex]::Escape($name))")
    if (!$saved.Success -or $saved.Index -le $after -or $saved.Index -ge $before) {
        throw "Unexpected publication order for $name"
    }
    $capture = Get-Item (Join-Path $resources "Generated/Screenshots/$name")
    if ($capture.Length -lt 10000) { throw "Truncated screenshot $name" }
    Copy-Item -LiteralPath $capture.FullName -Destination $output
}

function Measure-Patch([string]$name, [double]$horizontal, [double]$vertical = 0.5) {
    $image = [Drawing.Bitmap]::new((Join-Path $output $name))
    try {
        $centerX = [int]($image.Width * $horizontal)
        $centerY = [int]($image.Height * $vertical)
        $red = $green = $blue = 0.0
        foreach ($row in ($centerY - 8)..($centerY + 8)) {
            foreach ($column in ($centerX - 8)..($centerX + 8)) {
                $pixel = $image.GetPixel($column, $row)
                $red += $pixel.R
                $green += $pixel.G
                $blue += $pixel.B
            }
        }
        return @{ R = $red / 289; G = $green / 289; B = $blue / 289 }
    }
    finally { $image.Dispose() }
}

function Measure-FramesBeforePublication([string]$log, [int]$publication) {
    $matches = [regex]::Matches($log.Substring(0, $publication),
        '\[CPU_RAW\] \{"event":"frame-timing","renderFrameIntervalMs":(?<ms>[\d.]+),')
    $intervals = @($matches | ForEach-Object {
        [double]::Parse($_.Groups['ms'].Value, [Globalization.CultureInfo]::InvariantCulture)
    } | Sort-Object)
    if ($intervals.Count -lt 30) { throw 'Too few normal frames ran before GI publication' }
    $p95 = $intervals[[int]([Math]::Ceiling($intervals.Count * 0.95) - 1)]
    $p99 = $intervals[[int]([Math]::Ceiling($intervals.Count * 0.99) - 1)]
    Write-Host "Before publication: $($intervals.Count) frame intervals, P95 $p95 ms, P99 $p99 ms"
}

$previousDelay = $env:VULKANLEARN_SURFEL_TEST_DELAY_MS
$previousSecondDelay = $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS
$previousTiming = $env:VL_GPU_TIMING_RAW
try {
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '2000'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '0'
    $env:VL_GPU_TIMING_RAW = '1'

    $early = Invoke-Probe 'early' $emissive 8 @(
        $floorPose, 'debugview 91', "screenshot $earlyShot")
    $earlyPublication = (Check-Publications $early 1 2000)[0].Index
    Check-Screenshot $early $earlyShot -before $earlyPublication
    if (!$early.Substring(0, $earlyPublication).Contains('Camera pose set:')) {
        throw 'Camera command did not take effect before GI publication'
    }
    Measure-FramesBeforePublication $early $earlyPublication

    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '3000'
    $partial = Invoke-Probe 'partial' $emissive 58 @(
        $floorPose, 'debugview 91', "screenshot $partialShot", 'debugview 92', "screenshot $coverageShot")
    $partialPublications = @(Check-Publications $partial 1)
    $secondBake = [regex]::Match($partial, '\[SurfelGi\] world=1 revision=\d+ state=baked block=0 ')
    if ($partialPublications[0].Groups['block'].Value -ne '1' -or !$secondBake.Success -or
        $secondBake.Index -le $partialPublications[0].Index) {
        throw 'The camera-side block did not publish before the other block finished baking'
    }
    Check-Screenshot $partial $partialShot $partialPublications[0].Index $secondBake.Index
    Check-Screenshot $partial $coverageShot $partialPublications[0].Index $secondBake.Index

    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '5000'
    $switch = Invoke-Probe 'switch' $emissive 26 @(
        "loadworld $ordinary", "loadworld $emissive") -frames 390
    $firstWorld = Check-Publications $switch 1 -count 1
    $switched = $switch.IndexOf("loadworld $ordinary")
    $oldSecondBake = [regex]::Match($switch, '\[SurfelGi\] world=1 revision=\d+ state=baked block=0 ')
    if ($switched -le $firstWorld.Index -or
        ($oldSecondBake.Success -and $oldSecondBake.Index -le $switched) -or
        (!$oldSecondBake.Success -and $switch -notmatch '\[SurfelGi\] world=1 revision=\d+ state=superseded') -or
        $switch -match '\[SurfelGi\] world=1 revision=\d+ state=upload block=0 ' -or
        $switch -match '\[SurfelGi\] world=2 revision=\d+ state=published') {
        throw 'A stale block survived the World switch, or was not pending when the switch started'
    }
    $null = Check-Publications $switch 3

    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '1'
    $late = Invoke-Probe 'late' $emissive 58 @(
        $floorPose, 'debugview 91', "screenshot $lateShot",
        'camera pose 55 185 231 55 0 230', "screenshot $doorShot") -frames 95
    $latePublication = (Check-Publications $late 1)[1].Index
    Check-Screenshot $late $lateShot $latePublication
    Check-Screenshot $late $doorShot $latePublication
    $sun = Invoke-Probe 'directional' $directional 58 @(
        $floorPose, 'debugview 91', "screenshot $directionalShot") -frames 95
    Check-Screenshot $sun $directionalShot (Check-Publications $sun 1)[1].Index

    $earlyLeft = Measure-Patch $earlyShot 0.37
    $earlyRight = Measure-Patch $earlyShot 0.63
    $partialLeft = Measure-Patch $partialShot 0.37
    $partialRight = Measure-Patch $partialShot 0.63
    $lateLeft = Measure-Patch $lateShot 0.37
    $lateRight = Measure-Patch $lateShot 0.63
    $coverageLeft = Measure-Patch $coverageShot 0.37
    $coverageRight = Measure-Patch $coverageShot 0.63
    if ($earlyLeft.R -gt 1 -or $earlyRight.R -gt 1 -or $partialLeft.R -gt 1 -or
        $partialRight.R -lt 50 -or $lateLeft.R -lt 50 -or
        [Math]::Abs($lateRight.R - $partialRight.R) -gt 1 -or
        $coverageLeft.R -lt 200 -or $coverageLeft.G -lt 100 -or
        $coverageRight.R -gt 5 -or $coverageRight.G -lt 200) {
        throw 'Expected dark -> one lit block (orange/green coverage) -> two lit blocks'
    }
    $door = Measure-Patch $doorShot 0.28
    $wall = Measure-Patch $doorShot 0.74
    $directionalBounce = Measure-Patch $directionalShot 0.5
    if ($door.R -lt 10 -or $wall.R -gt 1 -or $directionalBounce.R -lt 20) {
        throw "Door, wall or directional bounce regression (R: $($door.R), $($wall.R), $($directionalBounce.R))"
    }
    Write-Host ('Offscreen lamp, red mean L/R: early={0:F2}/{1:F2}, partial={2:F2}/{3:F2}, final={4:F2}/{5:F2}' -f
        $earlyLeft.R, $earlyRight.R, $partialLeft.R, $partialRight.R, $lateLeft.R, $lateRight.R)
    Write-Host ('Door/wall/directional red mean: {0:F2}/{1:F2}/{2:F2}' -f $door.R, $wall.R, $directionalBounce.R)
    Write-Host "Surfel GI progressive smoke passed. Output: $output"
}
finally {
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = $previousDelay
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = $previousSecondDelay
    $env:VL_GPU_TIMING_RAW = $previousTiming
}
