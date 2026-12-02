[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$PreviewDir,
    [string]$Color = 'c001'
)

$ErrorActionPreference = 'Stop'
$py = 'C:\Program Files\Python314\python.exe'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path

& $py (Join-Path $PSScriptRoot 'build_preview_assets.py') `
    --root $root --preview-dir $PreviewDir --color $Color

& (Join-Path $PSScriptRoot 'capture_dye.ps1') -Color $Color
