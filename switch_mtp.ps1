<#
  Shared MTP helpers for switch_upload.ps1 / switch_fetch.ps1 (dot-sourced).

  Works with any MTP responder on the Switch (DBI "MTP responder", Haze, Tinfoil):
  start it, connect USB, and the console shows up in Explorer under "This PC".
  Uses the Windows Shell (Explorer's own MTP support), so nothing to install.
#>

$script:shell = New-Object -ComObject Shell.Application

# Full file name of a Shell item (Explorer may hide extensions in .Name).
function Get-MtpItemName($item) {
    $n = $null
    try { $n = $item.ExtendedProperty("System.FileName") } catch {}
    if (-not $n) { $n = $item.Name }
    return $n
}

function Get-MtpChild($folder, [string]$name) {
    foreach ($i in $folder.Items()) {
        if ((Get-MtpItemName $i) -eq $name -or $i.Name -eq $name) { return $i }
    }
    return $null
}

# The SD card root folder of the Switch. -Device / -Storage narrow the search
# (wildcards); by default the first portable device storage that has a "switch"
# folder at its root is used.
function Get-SwitchRoot([string]$Device = "*", [string]$Storage = "*") {
    $pc = $script:shell.NameSpace(17) # "This PC"
    foreach ($dev in $pc.Items()) {
        if ($dev.Name -notlike $Device) { continue }
        $df = $null
        try { $df = $dev.GetFolder } catch { continue }
        if (-not $df) { continue }
        foreach ($st in $df.Items()) {
            if (-not $st.IsFolder -or $st.Name -notlike $Storage) { continue }
            $sf = $st.GetFolder
            if ($sf -and (Get-MtpChild $sf "switch")) {
                Write-Host "MTP: using '$($dev.Name)' / '$($st.Name)'"
                return $sf
            }
        }
    }
    throw "No Switch found over MTP. Start the MTP responder (DBI / Haze), connect USB, and check it shows in Explorer under This PC."
}

# Folder object for a path like "switch/engines" under the root; -Create makes missing folders.
function Get-MtpFolder($root, [string]$path, [switch]$Create) {
    $f = $root
    foreach ($part in ($path -split "[/\\]" | Where-Object { $_ })) {
        $c = Get-MtpChild $f $part
        if (-not $c) {
            if (-not $Create) { return $null }
            $f.NewFolder($part)
            Start-Sleep -Milliseconds 500
            $c = Get-MtpChild $f $part
            if (-not $c) { throw "could not create folder '$part'" }
        }
        $f = $c.GetFolder
    }
    return $f
}

# Names of the items in a device folder (files and folders).
function Get-MtpList($root, [string]$path) {
    $f = Get-MtpFolder $root $path
    if (-not $f) { return @() }
    return @($f.Items() | ForEach-Object { Get-MtpItemName $_ })
}

# Copy a local file into a device folder and wait until it has arrived.
# An existing file of the same name may make Windows ask "Replace or skip" once.
function Send-MtpFile($root, [string]$local, [string]$remoteDir) {
    if (-not (Test-Path $local)) { Write-Warning "missing: $local"; return }
    $name = Split-Path $local -Leaf
    $size = (Get-Item $local).Length
    $dest = Get-MtpFolder $root $remoteDir -Create
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $dest.CopyHere((Resolve-Path $local).Path, 0x10 + 0x400) # yes-to-all, no error UI
    # CopyHere returns at once and Explorer copies in the background. Shell folder
    # listings over MTP are cached, so re-open the folder on each poll; the file
    # counts as done once it reports the full size, or once its size has stopped
    # changing for a few seconds (some responders report sizes late or rounded).
    $last = -1; $stable = 0
    while ($true) {
        Start-Sleep -Milliseconds 1000
        $fresh = Get-MtpFolder $root $remoteDir
        $it = if ($fresh) { Get-MtpChild $fresh $name } else { $null }
        $cur = -1
        if ($it) {
            try { $cur = [int64]$it.ExtendedProperty("System.Size") } catch {}
            if ($cur -le 0) { $cur = [int64]$it.Size }
        }
        Write-Host -NoNewline ("`r  copying {0}: {1:N1} / {2:N1} MB   " -f $name, ([math]::Max($cur, 0) / 1MB), ($size / 1MB))
        if ($cur -ge $size) { break }
        if ($cur -gt 0 -and $cur -eq $last) { $stable++ } else { $stable = 0 }
        if ($stable -ge 5 -and $sw.Elapsed.TotalSeconds -gt 10) { break }
        $last = $cur
        if ($sw.Elapsed.TotalSeconds -gt 600) { Write-Host ""; throw "timed out copying $name (check for a hidden 'Replace or skip' window)" }
    }
    Write-Host ""
    "{0,-28} {1,7:N1} MB  {2,5:N1} s  -> {3}/" -f $name, ($size / 1MB), $sw.Elapsed.TotalSeconds, $remoteDir
}

# Copy a device file into a local folder and wait for it. Returns $true if copied.
function Get-MtpFile($root, [string]$remoteDir, [string]$name, [string]$localDir) {
    $src = Get-MtpFolder $root $remoteDir
    if (-not $src) { return $false }
    $it = Get-MtpChild $src $name
    if (-not $it -or $it.IsFolder) { return $false }
    New-Item -ItemType Directory -Force -Path $localDir | Out-Null
    $size = [int64]$it.Size
    $target = Join-Path $localDir $name
    if (Test-Path $target) { Remove-Item $target -Force }
    $script:shell.NameSpace((Resolve-Path $localDir).Path).CopyHere($it, 0x10 + 0x400 + 0x4)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while (-not (Test-Path $target) -or (Get-Item $target).Length -lt $size) {
        Start-Sleep -Milliseconds 300
        if ($sw.Elapsed.TotalSeconds -gt 300) { Write-Warning "timed out: $remoteDir/$name"; return $false }
    }
    Write-Host ("  {0,-60} {1,8:N0} KB" -f "$remoteDir/$name", ($size / 1KB))
    return $true
}

# Delete a device file or folder (permanent on MTP; Windows may ask to confirm).
function Remove-MtpItem($root, [string]$remoteDir, [string]$name) {
    $f = Get-MtpFolder $root $remoteDir
    if (-not $f) { return }
    $it = Get-MtpChild $f $name
    if ($it) { $it.InvokeVerb("delete") }
}
