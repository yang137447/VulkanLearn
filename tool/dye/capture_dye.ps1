[CmdletBinding()]
param(
    [string]$Color = 'c001',
    [string]$Scene = '',
    [string]$Name = '',
    [int]$TimeoutSeconds = 300
)

$ErrorActionPreference = 'Stop'
if (-not $Scene) { $Scene = "Maps/SC_dye_lod/SC_dye_lod_$Color.json" }
if (-not $Name) { $Name = "dye-$Color" }
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
$output = Join-Path $config.resourcePath 'Generated/Dye'
New-Item -ItemType Directory -Path $output -Force | Out-Null
$image = Join-Path $config.resourcePath "Generated/Screenshots/$Name.bmp"
$arguments = "--initial-scene $Scene --no-dev-ui --console-command `"tonemap 3`" --console-command `"bloom strength 0`" --console-command `"screenshot $Name.bmp`" --console-command-delay 240"
$process = $null
try {
    $process = Start-Process -FilePath (Join-Path $root 'build/bin/main_editor.exe') `
        -WorkingDirectory $root -ArgumentList $arguments -WindowStyle Hidden `
        -RedirectStandardOutput (Join-Path $output "$Name.log") `
        -RedirectStandardError (Join-Path $output "$Name.err.log") -PassThru
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    do {
        Start-Sleep -Milliseconds 250
        $process.Refresh()
        if ($process.HasExited) { throw "Renderer exited before capture; see $output/$Name.log" }
        $ready = (Test-Path -LiteralPath $image) -and
            ((Get-Content (Join-Path $output "$Name.log") -Tail 12) -match 'Screenshot saved:')
    } until ($ready -or (Get-Date) -ge $deadline)
    if (-not $ready) { throw "Timed out waiting for screenshot; see $output/$Name.log" }
    $log = Get-Content (Join-Path $output "$Name.log") -Raw
    $errors = Get-Content (Join-Path $output "$Name.err.log") -Raw
    if (($log + $errors) -match 'Validation Error:|\[Diagnostics\]\[Error\]') {
        throw "Renderer reported an error during capture; see $output/$Name.log"
    }
    Write-Output $image
}
finally {
    if ($process -and -not $process.HasExited) { Stop-Process -Id $process.Id }
}
