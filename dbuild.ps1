<#
.SYNOPSIS
  One-command engine build inside a devkitPro Docker container (Windows side).

.DESCRIPTION
  Keeps a long-lived container so the one-time dependency install
  (docker/provision.sh) is paid once, then reuses it for fast incremental builds.
  Mounts your Source tree at /mnt/d/Source inside the container to match the path
  the Ren'Py CMake build dir was configured with.

  Rebuild the environment from scratch:  docker rm -f switch-engines-build

.PARAMETER Engines
  Engines to build: renpy, godot3, godot4. Default: all.

.PARAMETER Image
  devkitPro image (default devkitpro/devkita64:latest).

.PARAMETER Jobs
  Parallel jobs (default 8).

.PARAMETER SourceRoot
  Host path to your Source folder (default D:\Source).

.PARAMETER Container
  Container name (default switch-engines-build).

.EXAMPLE
  .\dbuild.ps1
.EXAMPLE
  .\dbuild.ps1 godot4 -Jobs 4
#>
[CmdletBinding()]
param(
    [Parameter(ValueFromRemainingArguments = $true, Position = 0)]
    [string[]]$Engines,
    [string]$Image      = "devkitpro/devkita64:latest",
    [int]$Jobs          = 8,
    [string]$SourceRoot = "D:\Source",
    [string]$Container  = "switch-engines-build"
)

$ErrorActionPreference = "Stop"

if (-not (Get-Command docker -ErrorAction SilentlyContinue)) {
    Write-Error "docker not found on PATH"; exit 1
}

# Docker Desktop parses drive-letter mounts only with forward slashes: D:/Source.
$hostPath = ($SourceRoot -replace '\\', '/').TrimEnd('/')
$mount    = "/mnt/d/Source"
$engArg   = if ($Engines) { $Engines -join " " } else { "" }

$names = (docker ps -a --format '{{.Names}}')
if ($names -contains $Container) {
    $running = (docker ps --format '{{.Names}}')
    if (-not ($running -contains $Container)) {
        Write-Host "[dbuild] starting existing container '$Container'" -ForegroundColor Green
        docker start $Container | Out-Null
    }
} else {
    Write-Host "[dbuild] creating container '$Container' from $Image" -ForegroundColor Green
    Write-Host "         mount: $hostPath -> $mount" -ForegroundColor DarkGray
    docker run -d --name $Container -v "${hostPath}:${mount}" $Image sleep infinity | Out-Null
}

Write-Host "[dbuild] provisioning (first run installs deps; later runs are instant)" -ForegroundColor Green
docker exec $Container bash "$mount/switch-picker/docker/provision.sh"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[dbuild] building: $(if ($engArg) { $engArg } else { 'all engines' })  (JOBS=$Jobs)" -ForegroundColor Green
$inner = "git config --global --add safe.directory '*'; cd '$mount/switch-picker' && bash build_engines.sh $engArg"
docker exec -e "JOBS=$Jobs" $Container bash -lc $inner
exit $LASTEXITCODE
