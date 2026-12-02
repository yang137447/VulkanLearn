[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$PreviewRoot,
    [string[]]$Colors = @('c001', 'c002', 'c034', 'c040'),
    [string]$BakeScript = '',
    [string]$BakeOutRoot = '',
    [string]$ResSubdir = 'character\players2025test\fashigh_f_5004\b_f_5004a_dp5_dye'
)

$ErrorActionPreference = 'Stop'
$py = 'C:\Program Files\Python314\python.exe'
$py27 = 'C:\Python27\python.exe'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

foreach ($color in $Colors) {
    $payload = Join-Path $PreviewRoot "vl_preview_$color"
    if (-not (Test-Path -LiteralPath $payload)) {
        if (-not $BakeScript -or -not $BakeOutRoot) {
            throw "Missing preview payload $payload; pass -BakeScript and -BakeOutRoot to generate it."
        }
        & $py27 $BakeScript --dp 5 --color $color `
            --out (Join-Path $BakeOutRoot "dp5_dye_stage_$color") `
            --res-subdir $ResSubdir --preview-export $payload
        if ($LASTEXITCODE -ne 0) { throw "Bake failed for $color" }
    }
    & $py (Join-Path $PSScriptRoot 'build_preview_assets.py') `
        --root $root --preview-dir $payload --color $color
    if ($LASTEXITCODE -ne 0) { throw "Asset build failed for $color" }
    & (Join-Path $PSScriptRoot 'capture_dye.ps1') -Color $color
    if ($LASTEXITCODE -ne 0) { throw "Capture failed for $color" }
    $config = Get-Content (Join-Path $root 'config/config.json') -Raw | ConvertFrom-Json
    $bmp = Join-Path $config.resourcePath "Generated/Screenshots/dye-$color.bmp"
    & $py -c "from PIL import Image; import sys; p=sys.argv[1]; Image.open(p).save(p.replace('.bmp','.png'))" $bmp
    if ($LASTEXITCODE -ne 0) { throw "PNG conversion failed for $color" }
}
