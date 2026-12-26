<#
.SYNOPSIS
  Upload freshly built engine NROs (and optionally the picker) to the Switch over MTP.

.DESCRIPTION
  Start an MTP responder on the Switch (DBI "MTP responder", Haze, ...) and connect
  USB. Copies dist\engines\<name>_loader.nro to sdmc:/switch/engines/, where the
  picker launches them from. Windows may ask once to replace an existing file.

.EXAMPLE
  .\switch_upload.ps1                         # godot4 only
  .\switch_upload.ps1 godot4,godot4mono,godot3
  .\switch_upload.ps1 godot4 -Picker -PickerDir switch
  .\switch_upload.ps1 godot4 -ResetDiagCache  # also delete switch/godot4/diag_* (DEKO3D_BAKE_SHOW caches)
#>
param(
    [string[]]$Engines = @("godot4"),
    [switch]$Picker,                 # also upload game_picker.nro
    [string]$PickerDir = "switch",   # SD card folder the picker lives in
    [switch]$ResetDiagCache,
    [string]$Device = "*",           # MTP device name filter (wildcards), e.g. "*Switch*"
    [string]$Storage = "*"           # storage name filter, e.g. "*SD*"
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "switch_mtp.ps1")
$root = Get-SwitchRoot $Device $Storage

$map = @{
    "godot4"     = "godot4_loader.nro"
    "godot4mono" = "godot4_mono_loader.nro"
    "godot3"     = "godot3_loader.nro"
    "renpy"      = "renpy_loader.nro"
}

foreach ($e in $Engines) {
    $name = $map[$e]
    if (-not $name) { Write-Warning "unknown engine '$e' (use: $($map.Keys -join ', '))"; continue }
    Send-MtpFile $root (Join-Path $PSScriptRoot "dist\engines\$name") "switch/engines"
}

if ($Picker) {
    Send-MtpFile $root (Join-Path $PSScriptRoot "game_picker.nro") $PickerDir
}

if ($ResetDiagCache) {
    foreach ($d in Get-MtpList $root "switch/godot4") {
        if ($d -like "diag_*") {
            Remove-MtpItem $root "switch/godot4" $d
            "removed switch/godot4/$d"
        }
    }
}
