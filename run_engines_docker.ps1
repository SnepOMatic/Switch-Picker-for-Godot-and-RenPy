<#
.SYNOPSIS
  Build the Switch engine loader NROs inside a Linux devkitPro Docker container.

.DESCRIPTION
  Runs build_engines.sh inside your devkitPro image. The host Source tree is mounted
  at /mnt/d/Source on purpose: the Ren'Py CMake build dir was configured under WSL at
  /mnt/d/..., so reusing that exact path lets the incremental build work and keeps the
  picker's relative repo paths (../godot, ../renpy_switch/RenpySwitch) valid.

  The image must already contain the devkitPro toolchain plus the build deps that
  RenpySwitch/setup.bash installs (python3.13, Cython, portlibs, custom libpython)
  and Godot's Switch portlibs.

.PARAMETER Image
  Docker image tag to run in (required), e.g. my-devkitpro:latest

.PARAMETER Engines
  Optional engines to build: renpy, godot3, godot4. Default: all of them.

.PARAMETER Jobs
  Parallel build jobs passed as JOBS= (default 8).

.PARAMETER SourceRoot
  Host path to your Source folder (default D:\Source).

.PARAMETER Tty
  Allocate a TTY (docker -t) for colored/progress output. Omit in non-console hosts.

.EXAMPLE
  .\run_engines_docker.ps1 my-devkitpro:latest

.EXAMPLE
  .\run_engines_docker.ps1 my-devkitpro:latest godot4 -Jobs 4
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Image,

    [Parameter(ValueFromRemainingArguments = $true, Position = 1)]
    [string[]]$Engines,

    [int]$Jobs = 8,

    [string]$SourceRoot = "D:\Source",

    [switch]$Tty
)

$ErrorActionPreference = "Stop"

# Docker (Desktop) parses drive-letter colons only with forward slashes: D:/Source.
$hostPath    = ($SourceRoot -replace '\\', '/').TrimEnd('/')
$mountTarget = "/mnt/d/Source"
$scriptDir   = "$mountTarget/switch-picker"

$enginesArg = ""
if ($Engines) { $enginesArg = ($Engines -join " ") }

# Bind-mounted repos trip git's "dubious ownership" guard; allow them, then build.
$inner = "git config --global --add safe.directory '*'; cd '$scriptDir' && JOBS=$Jobs bash build_engines.sh $enginesArg"

$dockerArgs = @("run", "--rm", "-i")
if ($Tty) { $dockerArgs += "-t" }
$dockerArgs += @(
    "-v", "${hostPath}:${mountTarget}",
    "-w", $scriptDir,
    $Image,
    "bash", "-lc", $inner
)

Write-Host "==> docker $($dockerArgs -join ' ')" -ForegroundColor Green
Write-Host "    mount : $hostPath -> $mountTarget" -ForegroundColor DarkGray
Write-Host "    engines: $(if ($enginesArg) { $enginesArg } else { 'all' })  jobs: $Jobs" -ForegroundColor DarkGray

& docker @dockerArgs
exit $LASTEXITCODE
