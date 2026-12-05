param(
    [string]$BuildDirectory = 'build-surfel',
    [string]$OutputDirectory = 'artifacts/sponza-query-cost',
    [ValidateSet('near-pillar', 'far-pillar', 'balcony')]
    [string]$OmitOccluder = 'near-pillar'
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$game = (Resolve-Path (Join-Path $root "$BuildDirectory/bin/main_game.exe")).Path
$output = (New-Item -ItemType Directory -Path (Join-Path $root $OutputDirectory) -Force).FullName
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$resources = (Resolve-Path (Join-Path $root $config.resourcePath)).Path
$paired = [ordered]@{
    withOccluder = 'Maps/SC_surfel_sponza/SC_surfel_sponza_gi.json'
    withoutOccluder = "Generated/Validation/QA_sponza_gi_without_$OmitOccluder.json"
}

py -3 (Join-Path $PSScriptRoot 'make-sponza-gi-proxy.py') --omit-occluder $OmitOccluder
if ($LASTEXITCODE -ne 0) { throw 'Failed to generate the Sponza occlusion control' }
$full = Get-Content (Join-Path $resources $paired.withOccluder) -Raw | ConvertFrom-Json
$control = Get-Content (Join-Path $resources $paired.withoutOccluder) -Raw | ConvertFrom-Json
function Json-Key($value) { ConvertTo-Json -InputObject $value -Depth 16 -Compress }
if (!$full.surfelGi -or !$control.surfelGi -or
    (Json-Key $full.objects) -ne (Json-Key $control.objects) -or
    $full.surfelGiProxy.Count -ne $control.surfelGiProxy.Count -or
    $full.surfelGiProxy[-1].role -ne 'occluder' -or $control.surfelGiProxy[-1].role -ne 'occluder') {
    throw 'Occlusion A/B must keep identical draw objects, lights, camera and GI group roles'
}
for ($group = 0; $group -lt $full.surfelGiProxy.Count - 1; ++$group) {
    if ((Json-Key $full.surfelGiProxy[$group]) -ne (Json-Key $control.surfelGiProxy[$group])) {
        throw 'Occlusion A/B changed a non-occluder group'
    }
}
$originalTriangles = @($full.surfelGiProxy[-1].triangles | ForEach-Object { Json-Key $_ })
$controlTriangles = @($control.surfelGiProxy[-1].triangles | ForEach-Object { Json-Key $_ })
if ($controlTriangles.Count -ge $originalTriangles.Count -or
    @($controlTriangles | Where-Object { $_ -notin $originalTriangles }).Count -gt 0) {
    throw 'Occlusion A/B must only remove occluder triangles'
}

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$savedDelay = $env:VULKANLEARN_SURFEL_TEST_DELAY_MS
$savedSecondDelay = $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS
try {
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = '0'
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = '0'
    foreach ($label in $paired.Keys) {
        $shot = "sponza_${OmitOccluder}_${label}_${stamp}.bmp"
        $stdout = Join-Path $output "$OmitOccluder-$label.stdout.log"
        $stderr = Join-Path $output "$OmitOccluder-$label.stderr.log"
        $arguments = @('--initial-scene', $paired[$label], '--worker-thread-count', '2',
            '--no-dev-ui', '--validation', '--frame-limit', '60', '--exit-after-frames', '115',
            '--console-command-delay', '84', '--console-command', '"debugview 91"',
            '--console-command', """screenshot $shot""")
        $process = Start-Process -FilePath $game -WorkingDirectory $root -WindowStyle Hidden -PassThru `
            -ArgumentList $arguments -RedirectStandardOutput $stdout -RedirectStandardError $stderr
        if (!$process.WaitForExit(120000)) {
            Stop-Process -Id $process.Id
            throw "Sponza occlusion A/B $label timed out"
        }
        $log = Get-Content $stdout -Raw
        $errors = Get-Content $stderr -Raw
        $publications = [regex]::Matches($log, 'state=published block=([01])')
        $saved = [regex]::Match($log, "Screenshot saved:[^\r\n]*$([regex]::Escape($shot))")
        if ($process.ExitCode -ne 0 -or $log -notmatch 'EngineLoop teardown complete' -or
            $log -notmatch 'Debug view mode set to 91\b' -or $publications.Count -ne 2 -or
            $publications[0].Groups[1].Value -eq $publications[1].Groups[1].Value -or
            !$saved.Success -or $saved.Index -le $publications[1].Index -or
            "$log`n$errors" -match '\[Diagnostics\]\[Error\]|state=unavailable|Validation Error|VUID-') {
            throw "Sponza occlusion A/B $label failed. See $stdout and $stderr"
        }
        Copy-Item -LiteralPath (Join-Path $resources "Generated/Screenshots/$shot") `
            -Destination (Join-Path $output "$OmitOccluder-$label.bmp")
    }
}
finally {
    $env:VULKANLEARN_SURFEL_TEST_DELAY_MS = $savedDelay
    $env:VULKANLEARN_SURFEL_TEST_SECOND_DELAY_MS = $savedSecondDelay
}
