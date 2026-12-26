<#
.SYNOPSIS
  Download diagnosis files from the Switch over MTP into engine-picker\switch_logs\.

.DESCRIPTION
  Start an MTP responder on the Switch (DBI "MTP responder", Haze, ...) and connect USB.

  Without -Get it grabs the usual set: the newest Godot 4 / Godot 3 logs,
  deko3d_errors.txt, exit_trace.txt, crash.txt, sdmc:/godot/dump/*, the scene
  fragment GLSL dumps and the newest Atmosphere crash reports.

  With -Get it grabs exactly what is asked, as SD-card paths with wildcards:
     "godot/glsl/*frag*.glsl"          every match
     "godot/logs/godot4_*.txt|2"       the newest 2 matches (name order = time order)
     "godot/dump/*"                    a whole folder
  Each file keeps its SD-card folder structure under the run folder.

  Every run writes switch_logs\<yyyyMMdd_HHmmss>\, a MANIFEST.txt listing what was
  fetched or missing, and switch_logs\LATEST.txt pointing at the run folder, so the
  results can be read straight from disk.

.EXAMPLE
  .\switch_fetch.ps1
  .\switch_fetch.ps1 -Get "godot/logs/godot4_*.txt|1","godot/glsl/*frag*.glsl" -Clean
#>
param(
    [string[]]$Get,          # explicit SD-card paths/patterns (see above); replaces the default set
    [int]$Logs = 1,          # default set: newest N logs per engine
    [int]$Crashes = 2,       # default set: newest N Atmosphere crash reports
    [switch]$AllGlsl,        # default set: every GLSL dump, not only scene fragment shaders
    [switch]$Clean,          # afterwards delete godot/dump, godot/glsl and deko3d_errors.txt on the Switch
    [switch]$NoOpen,         # don't open the folder in Explorer
    [string]$Device = "*",
    [string]$Storage = "*",
    [string]$OutRoot = (Join-Path $PSScriptRoot "switch_logs")
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "switch_mtp.ps1")
$root = Get-SwitchRoot $Device $Storage
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$out = Join-Path $OutRoot $stamp
New-Item -ItemType Directory -Force -Path $out | Out-Null
"Fetching into $out"

$fetched = New-Object System.Collections.Generic.List[string]
$missing = New-Object System.Collections.Generic.List[string]

# "dir/pattern" or "dir/pattern|N" -> fetch matches (newest N) into <out>\dir\.
function Fetch-Pattern([string]$spec) {
    $limit = 0
    if ($spec -match '^(.*)\|(\d+)$') { $spec = $Matches[1]; $limit = [int]$Matches[2] }
    $spec = $spec.Trim().TrimStart('/').Replace('\', '/')
    $dir = ($spec -replace '/[^/]*$', '')
    if ($dir -eq $spec) { $dir = "" }
    $pat = Split-Path $spec -Leaf
    $names = @(Get-MtpList $root $dir | Where-Object { $_ -like $pat } | Sort-Object)
    if ($limit -gt 0) { $names = @($names | Select-Object -Last $limit) }
    if ($names.Count -eq 0) { $missing.Add($spec); Write-Host "  (none) $spec"; return }
    $dest = if ($dir) { Join-Path $out ($dir -replace '/', '\') } else { $out }
    foreach ($n in $names) {
        if (Get-MtpFile $root $dir $n $dest) { $fetched.Add("$dir/$n") } else { $missing.Add("$dir/$n") }
    }
}

if (-not $Get) {
    $Get = @(
        "godot/logs/godot4_*.txt|$Logs",
        "godot/logs/godot3_*.txt|$Logs",
        "godot/deko3d_errors.txt",
        "godot/exit_trace.txt",
        "godot/crash.txt",
        "godot/dump/*",
        $(if ($AllGlsl) { "godot/glsl/*" } else { "godot/glsl/SceneForwardMobileShaderRD*frag*" }),
        "atmosphere/crash_reports/*.log|$Crashes"
    )
}
foreach ($spec in $Get) { Fetch-Pattern $spec }

if ($Clean) {
    # Whole folders in one go (one confirmation each), plus the error log.
    foreach ($d in "dump", "glsl") {
        if (Get-MtpFolder $root "godot/$d") { Remove-MtpItem $root "godot" $d; "removed godot/$d" }
    }
    if ($fetched.Contains("godot/deko3d_errors.txt")) { Remove-MtpItem $root "godot" "deko3d_errors.txt" }
}

$manifest = @("fetched $stamp", "requested:") + ($Get | ForEach-Object { "  $_" }) +
    @("files ($($fetched.Count)):") + ($fetched | ForEach-Object { "  $_" }) +
    @("missing ($($missing.Count)):") + ($missing | ForEach-Object { "  $_" })
$manifest | Set-Content -Encoding UTF8 (Join-Path $out "MANIFEST.txt")
$out | Set-Content -Encoding UTF8 (Join-Path $OutRoot "LATEST.txt")

"$($fetched.Count) file(s) fetched, $($missing.Count) missing. Manifest: $(Join-Path $out 'MANIFEST.txt')"
if (-not $NoOpen) { Invoke-Item $out }
