#
# mstsc smoke test: log in with the Windows Remote Desktop client to xrdp
# running in WSL on the same machine, over TLS, and check that an Xorg
# session (xorgxrdp) starts and its first client is running.
#
# Run setup_xrdp.sh in the WSL distribution first.
#
param(
    [string]$Distro = 'Ubuntu-24.04',
    # Address mstsc connects to. By default, ask the distribution:
    # under WSL 2 that is the VM's own address.
    # (mstsc refuses 127.0.0.1: "console session in progress".)
    [string]$Address = '',
    [int]$Port = 3390,
    [int]$TimeoutSec = 120,
    [string]$OutDir = (Join-Path $env:RUNNER_TEMP 'mstsc-smoke')
)

$ErrorActionPreference = 'Stop'
# Make wsl.exe print UTF-8 rather than UTF-16
$env:WSL_UTF8 = '1'
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$TestUser = 'smoke'
$XrdpLog = '/tmp/xrdp-smoke.log'
$SesmanLog = '/tmp/xrdp-sesman-smoke.log'

# xrdp log lines that show how far the connection got, in protocol order
$Milestones = [ordered]@{
    'TLS selected'                     = 'Selected TLS security'
    'MCS connect (client core data)'   = 'Connected client computer name'
    'Confirm Active PDU processed'     = 'xrdp_caps_process_pointer'
    'sesman login succeeded'           = 'login was successful - creating session'
    'session created'                  = 'session is available on display'
    'connecting to the display server' = 'Connecting to display server'
    'xorgxrdp connected'               = 'lib_mod_log_peer: xrdp_pid='
}

function Invoke-Wsl {
    wsl.exe -d $Distro -u root -- @args
}

function Get-XrdpLog {
    (Invoke-Wsl cat $XrdpLog 2>$null) -join "`n"
}

function Start-WslDaemon([string]$Name, [string]$Command) {
    Start-Process -FilePath wsl.exe -PassThru -NoNewWindow `
        -ArgumentList "-d $Distro -u root -- $Command" `
        -RedirectStandardOutput (Join-Path $OutDir "$Name-stdout.txt") `
        -RedirectStandardError (Join-Path $OutDir "$Name-stderr.txt")
}

function Save-Screenshot([string]$Name) {
    $path = Join-Path $OutDir $Name
    try {
        Add-Type -AssemblyName System.Windows.Forms, System.Drawing
        $b = [System.Windows.Forms.SystemInformation]::VirtualScreen
        $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($b.Left, $b.Top, 0, 0, $bmp.Size)
        $bmp.Save($path, [System.Drawing.Imaging.ImageFormat]::Png)
        $g.Dispose()
        $bmp.Dispose()
        Write-Host "Screenshot saved to $path"
    } catch {
        Write-Warning "Screenshot failed: $_"
    }
}

function Get-WindowTitles {
    Get-Process | Where-Object { $_.MainWindowTitle } |
        ForEach-Object { "$($_.ProcessName) [$($_.Id)]: $($_.MainWindowTitle)" }
}

$daemons = @()
$mstsc = $null
$failure = $null
$log = ''

try {
    wsl.exe --list --verbose | Write-Host
    if (-not $Address) {
        $Address = ((Invoke-Wsl hostname -I) -join ' ').Trim().Split(' ') |
            Where-Object { $_ -match '^\d+\.\d+\.\d+\.\d+$' -and $_ -notlike '127.*' } |
            Select-Object -First 1
        if (-not $Address) {
            throw 'could not find an IPv4 address for the WSL distribution'
        }
    }
    Write-Host "mstsc will connect to ${Address}:$Port"

    # --- test user ----------------------------------------------------------
    # mstsc only negotiates TLS when CredSSP is enabled, and with CredSSP it
    # asks for credentials before it connects unless some are saved. It
    # then sends the saved ones in the Client Info PDU, and xrdp logs in
    # with them. The password exists only for this run.
    $password = [guid]::NewGuid().ToString()
    # (Not through stdin: PowerShell would end the line with CRLF, and the
    # CR would become part of the password. A GUID needs no quoting.)
    Invoke-Wsl sh -c "echo '${TestUser}:$password' | chpasswd"
    if ($LASTEXITCODE -ne 0) {
        throw 'could not set the test user password'
    }

    # --- prepare the distribution ------------------------------------------
    # WSLg mounts its own read-only /tmp/.X11-unix into the distribution,
    # where Xorg could not create its socket. /var/run is a tmpfs, emptied
    # if the WSL VM restarted since setup_xrdp.sh ran.
    $prepare = @(
        'if mountpoint -q /tmp/.X11-unix; then umount /tmp/.X11-unix; fi'
        'if [ -L /tmp/.X11-unix ]; then rm /tmp/.X11-unix; fi'
        'mkdir -p /tmp/.X11-unix'
        'chmod 1777 /tmp/.X11-unix'
        'mkdir -p /var/run/xrdp'
        'chown xrdp:xrdp /var/run/xrdp'
        'ls -ld /tmp/.X11-unix /var/run/xrdp'
    ) -join '; '
    Invoke-Wsl sh -c $prepare | ForEach-Object { Write-Host "  $_" }

    # --- start sesman and xrdp ---------------------------------------------
    $daemons += Start-WslDaemon 'sesman' '/usr/local/sbin/xrdp-sesman --nodaemon'
    $daemons += Start-WslDaemon 'xrdp' '/usr/local/sbin/xrdp --nodaemon'

    $deadline = (Get-Date).AddSeconds(30)
    $listening = $false
    while ((Get-Date) -lt $deadline) {
        $tcp = New-Object System.Net.Sockets.TcpClient
        try {
            $tcp.Connect($Address, $Port)
            $listening = $true
            break
        } catch {
            Start-Sleep -Seconds 1
        } finally {
            $tcp.Dispose()
        }
    }
    if (-not $listening) {
        throw "xrdp is not listening on ${Address}:$Port"
    }
    Write-Host "xrdp is listening on ${Address}:$Port"

    # The probe above shows up as a connection in the log; look for
    # milestones only after it.
    $logStart = (Get-XrdpLog).Length

    # --- configure and start mstsc -----------------------------------------
    $client = 'HKCU\Software\Microsoft\Terminal Server Client'
    # Accept the self-signed certificate without a prompt
    reg.exe add $client /v AuthenticationLevelOverride /t REG_DWORD /d 0 /f | Out-Null
    # Skip the warnings added for .rdp files in the April 2026 update
    # (CVE-2026-26151): the one-time consent dialog, and the per-file
    # dialog listing the redirected resources.
    reg.exe add $client /v RdpLaunchConsentAccepted /t REG_DWORD /d 1 /f | Out-Null
    reg.exe add 'HKLM\Software\Policies\Microsoft\Windows NT\Terminal Services\Client' `
        /v RedirectionWarningDialogVersion /t REG_DWORD /d 1 /f | Out-Null
    # Pre-approve this host, as the "Don't ask me again for connections
    # to this computer" box of the unknown publisher warning does
    reg.exe add "$client\LocalDevices" /v $Address /t REG_DWORD /d 0xff /f | Out-Null
    # setup-wsl leaves the WSL welcome window open over the desktop
    Get-Process wslsettings -ErrorAction SilentlyContinue | Stop-Process -Force

    cmdkey.exe "/generic:TERMSRV/$Address" "/user:$TestUser" "/pass:$password" | Out-Null

    # mstsc warns about the publisher of any .rdp file it is asked to
    # open, so put the settings in Default.rdp, which mstsc reads for
    # connections started with /v:, as when an address is typed into it.
    $defaultRdp = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'Default.rdp'
    if (Test-Path $defaultRdp) {
        Remove-Item -Force $defaultRdp
    }
    @(
        "username:s:$TestUser"
        'prompt for credentials:i:0'
        'authentication level:i:0'
        'enablecredsspsupport:i:1'
        'negotiate security layer:i:1'
        'screen mode id:i:1'
        'desktopwidth:i:1024'
        'desktopheight:i:768'
        'session bpp:i:32'
        'autoreconnection enabled:i:0'
    ) | Set-Content -Path $defaultRdp -Encoding Unicode
    Copy-Item $defaultRdp (Join-Path $OutDir 'Default.rdp')

    $mstsc = Start-Process -FilePath mstsc.exe -PassThru `
        -ArgumentList "/v:${Address}:$Port"
    Write-Host "Started mstsc (pid $($mstsc.Id))"

    # --- wait for the milestones -------------------------------------------
    $reached = @{}
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    while ((Get-Date) -lt $deadline -and $reached.Count -lt $Milestones.Count) {
        Start-Sleep -Seconds 2
        $log = Get-XrdpLog
        $log = if ($log.Length -gt $logStart) { $log.Substring($logStart) } else { '' }
        foreach ($m in $Milestones.GetEnumerator()) {
            if (-not $reached.ContainsKey($m.Key) -and $log.Contains($m.Value)) {
                $reached[$m.Key] = $true
                Write-Host "Reached: $($m.Key)"
            }
        }
        if ($mstsc.HasExited) {
            break
        }
    }

    # Give the session time to draw its first client, or to fail
    Start-Sleep -Seconds 10
    Save-Screenshot 'mstsc.png'
    Write-Host 'Windows with a title:'
    Get-WindowTitles | ForEach-Object { Write-Host "  $_" }
    Write-Host "Session processes of ${TestUser}:"
    Invoke-Wsl ps -o 'pid,args' -u $TestUser | ForEach-Object { Write-Host "  $_" }

    $missing = $Milestones.Keys | Where-Object { -not $reached.ContainsKey($_) }
    if ($missing) {
        $failure = "connection did not reach: $($missing -join ', ')"
    } elseif ($mstsc.HasExited) {
        $failure = "mstsc exited with code $($mstsc.ExitCode)"
    } else {
        Invoke-Wsl pgrep -u $TestUser -x xterm | Out-Null
        if ($LASTEXITCODE -ne 0) {
            $failure = 'the session client (xterm) is not running'
        }
    }
} catch {
    $failure = "$_"
} finally {
    if ($mstsc -and -not $mstsc.HasExited) {
        Stop-Process -Id $mstsc.Id -Force
    }
    if ($Address) {
        cmdkey.exe "/delete:TERMSRV/$Address" | Out-Null
    }
    Invoke-Wsl pkill -x xrdp 2>$null
    Invoke-Wsl pkill -x xrdp-sesman 2>$null
    Invoke-Wsl pkill -u $TestUser 2>$null
    foreach ($d in $daemons) {
        if (-not $d.HasExited) {
            Stop-Process -Id $d.Id -Force -ErrorAction SilentlyContinue
        }
    }
    Get-XrdpLog | Set-Content -Path (Join-Path $OutDir 'xrdp.log')
    # sesman, Xorg (xorgxrdp) and chansrv logs
    wsl.exe -d $Distro -u root --cd $OutDir -- sh -c `
        "cp $SesmanLog xrdp-sesman.log; find / /run /tmp -xdev \( -name '.xorgxrdp.*.log' -o -name 'xrdp-chansrv.*.log' -o -name 'Xorg.*.log' -o -name '.xsession-errors' \) 2>/dev/null | xargs -r cp -t ."
}

Write-Host '----- xrdp.log -----'
Get-Content (Join-Path $OutDir 'xrdp.log') | Write-Host
Write-Host '----- xrdp-sesman.log -----'
Get-Content (Join-Path $OutDir 'xrdp-sesman.log') -ErrorAction SilentlyContinue | Write-Host
Write-Host '---------------------------'

if ($failure) {
    Write-Host "::error::mstsc smoke test failed: $failure"
    exit 1
}
Write-Host 'mstsc smoke test passed'
