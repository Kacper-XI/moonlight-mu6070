# Installs dist\Moonlight.wgt on the TV over the network. Usually started through install.cmd.
#
#   install.cmd                      find the TV and install or update Moonlight
#   install.cmd -TV 192.168.1.50     use this TV instead of searching
#   install.cmd -Uninstall           remove Moonlight, its settings and its pairings
param(
    [string]$TV,
    [switch]$Uninstall,
    [int]$WaitMinutes = 15,
    [int]$ApiPort = 8001
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$sdb = Join-Path $PSScriptRoot 'bin\sdb.exe'
$wgt = Join-Path $root 'dist\Moonlight.wgt'
$package = 'MLmu6070US'
$app = "$package.Moonlight"

function Stop-Install($message) {
    Write-Host "`n$message" -ForegroundColor Yellow
    exit 1
}

# Every Samsung TV describes itself here, even without developer mode
function Get-TV($ip) {
    try {
        (Invoke-RestMethod "http://${ip}:$ApiPort/api/v2/" -TimeoutSec 4 -UseBasicParsing).device
    } catch { $null }
}

# This PC's address as seen from the TV, which is what the TV has to be told
function Get-OwnAddress($ip) {
    $socket = New-Object Net.Sockets.UdpClient
    try {
        $socket.Connect($ip, 9)
        $socket.Client.LocalEndPoint.Address.ToString()
    } finally { $socket.Close() }
}

function Find-TVs {
    $networks = Get-NetIPConfiguration | Where-Object { $_.IPv4DefaultGateway } |
        ForEach-Object { $_.IPv4Address.IPAddress -replace '\.\d+$', '' } | Select-Object -Unique
    $attempts = foreach ($network in $networks) {
        foreach ($i in 1..254) {
            $client = New-Object Net.Sockets.TcpClient
            [pscustomobject]@{ IP = "$network.$i"; Client = $client; Task = $client.ConnectAsync("$network.$i", $ApiPort) }
        }
    }
    Start-Sleep -Milliseconds 2500
    foreach ($a in $attempts) {
        if ($a.Task.Status -eq 'RanToCompletion') {
            $device = Get-TV $a.IP
            if ($device.type -like 'Samsung*') { [pscustomobject]@{ IP = $a.IP; Name = $device.modelName; Model = $device.model } }
        }
        $a.Client.Close()
    }
}

# sdb reports most problems on stdout with exit code 0, so callers check the text
function Invoke-Sdb {
    $ErrorActionPreference = 'Continue'
    (& $sdb @args 2>&1 | ForEach-Object { "$_" }) -join "`n"
}

if (-not $Uninstall -and -not (Test-Path $wgt)) { Stop-Install "$wgt is missing. Build it with: node tools/package.mjs" }

# Find the TV
if (-not $TV) {
    Write-Host 'Looking for the TV...'
    $found = @(Find-TVs)
    # Tizen 3.0 is what 2017 models run. Their platform name starts with the year.
    $suitable = @($found | Where-Object { $_.Model -like '17_*' })
    if ($suitable.Count -ne 1) {
        $list = ($found | ForEach-Object { "  $($_.IP)  $($_.Name)" }) -join "`n"
        Stop-Install "Expected one 2017 Samsung TV, but found $($suitable.Count). Turn the TV on, or name it:`n  install.cmd -TV <address>`n$list"
    }
    $TV = $suitable[0].IP
}
$device = Get-TV $TV
if (-not $device) { Stop-Install "No Samsung TV answers at $TV. Is it turned on?" }
$own = Get-OwnAddress $TV
Write-Host "Found $($device.modelName) at $TV"

# Developer mode only lets the one PC in that was entered on the TV. TizenBrew needs that to be the TV itself.
$tizenBrew = $device.developerIP -in '127.0.0.1', '1.0.0.127' -and $own -ne $device.developerIP
$tizenBrewNote = "TizenBrew needs 127.0.0.1 as Host PC IP. Enter that again afterwards, the same way, and restart the TV."
if ($device.developerMode -ne '1' -or $device.developerIP -ne $own) {
    Write-Host @"

The TV has to allow this PC first. Its developer mode is $(if ($device.developerMode -eq '1') { "on, but for $($device.developerIP)" } else { 'off' }). On the TV:

  1. Press Home and open Apps.
  2. Type 12345 with the remote (123 button for on-screen digits). A Developer mode window opens.
  3. Turn it On and enter this Host PC IP:   $own
  4. Choose OK, then hold the power button on the remote until the TV restarts.
$(if ($tizenBrew) { "`n$tizenBrewNote`n" })
Waiting for the TV. This continues by itself (Ctrl+C to stop)...
"@ -ForegroundColor Cyan
    $end = (Get-Date).AddMinutes($WaitMinutes)
    do {
        if ((Get-Date) -gt $end) { Stop-Install 'The TV still does not allow this PC. Run this again when it does.' }
        Start-Sleep -Seconds 3
        $device = Get-TV $TV
    } until ($device -and $device.developerMode -eq '1' -and $device.developerIP -eq $own)
    Write-Host 'The TV allows this PC now.'
}

# Connect. The port opens a little later than the rest after a restart.
$serial = "${TV}:26101"
$serverWasRunning = [bool](Get-Process sdb -ErrorAction SilentlyContinue)
try {
    foreach ($attempt in 1..10) {
        $answer = Invoke-Sdb connect $TV
        if ((Invoke-Sdb devices) -match "(?m)^$([regex]::Escape($serial))\s+device\b") { break }
        if ($attempt -eq 10) { Stop-Install "The TV refuses the connection: $answer`nRestart it by holding the power button on the remote, then run this again." }
        Start-Sleep -Seconds 3
    }

    if ($Uninstall) {
        $answer = Invoke-Sdb -s $serial shell 0 vd_appuninstall $package
        if ($answer -notmatch 'uninstall completed') { Stop-Install "The TV didn't confirm the removal. Remove it there instead: Apps, Settings, Moonlight, Delete.`n$answer" }
        Write-Host 'Moonlight was removed.' -ForegroundColor Green
        exit 0
    }

    $folder = '/home/owner/share/tmp/sdk_tools'
    if ((Invoke-Sdb -s $serial capability) -match '(?m)^sdk_toolpath:(\S+)') { $folder = $Matches[1].TrimEnd('/') }

    Write-Host 'Copying...'
    $answer = Invoke-Sdb -s $serial push $wgt "$folder/Moonlight.wgt"
    if ($answer -notmatch '1 file\(s\) pushed') { Stop-Install "Copying to the TV failed:`n$answer" }

    Write-Host 'Installing...'
    $answer = Invoke-Sdb -s $serial shell 0 vd_appinstall $package "$folder/Moonlight.wgt"
    if ($answer -notmatch 'install completed') {
        $hint = if ($answer -match 'different certificate|author') {
            "`n`nThe TV has a Moonlight from another author. Remove it first: install.cmd -Uninstall"
        } elseif ($answer -match 'failed\[116\]') {
            "`n`nThis usually means that the TV has no space left for apps. Delete some, restart the TV and try again."
        }
        Stop-Install "The TV didn't install it:`n$answer$hint"
    }
    $null = Invoke-Sdb -s $serial shell 0 was_execute $app
    Write-Host 'Done. Moonlight is starting on the TV, and stays available under Apps.' -ForegroundColor Green
    if ($tizenBrew) { Write-Host "`n$tizenBrewNote" -ForegroundColor Cyan }
} finally {
    $null = Invoke-Sdb disconnect $TV
    if (-not $serverWasRunning) { $null = Invoke-Sdb kill-server }
}
