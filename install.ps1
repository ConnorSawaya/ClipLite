# Installs or updates ClipLite for the current user. No administrator rights needed.
# Works in Command Prompt and in PowerShell:
#   powershell -NoProfile -Command "irm https://raw.githubusercontent.com/ConnorSawaya/ClipLite/master/install.ps1 | iex"
# It downloads the latest release from GitHub, checks it, puts it in
# %LOCALAPPDATA%\Programs\ClipLite, adds a Start Menu shortcut and starts it.
# Settings and clips are never touched.

& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'  # the progress bar slows downloads down a lot
    [Net.ServicePointManager]::SecurityProtocol =
        [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    if (-not [Environment]::Is64BitOperatingSystem -or [Environment]::OSVersion.Version.Major -lt 10) {
        throw 'ClipLite needs 64-bit Windows 10 or 11.'
    }
    if (-not (Test-Path "$env:WINDIR\System32\mfplat.dll")) {
        throw 'ClipLite needs the Media Feature Pack. Add it in Windows Settings under Optional features, then run this again.'
    }

    $from = 'https://github.com/ConnorSawaya/ClipLite/releases/latest/download'
    $dir = Join-Path $env:LOCALAPPDATA 'Programs\ClipLite'
    $exe = Join-Path $dir 'ClipLite.exe'
    $new = Join-Path $dir 'ClipLite.new.exe'
    $first = -not (Test-Path $exe)

    New-Item -ItemType Directory -Force $dir | Out-Null
    try {
        Write-Host 'Downloading ClipLite...'
        Invoke-WebRequest "$from/ClipLite.exe" -OutFile $new -UseBasicParsing
        $sums = Join-Path $dir 'ClipLite.sha256'
        Invoke-WebRequest "$from/ClipLite.exe.sha256" -OutFile $sums -UseBasicParsing
        $expected = ((Get-Content $sums -Raw).Trim() -split '\s+')[0]
        Remove-Item $sums
        # Not Get-FileHash: Windows PowerShell can't load it when it was started from PowerShell 7.
        $sha = [Security.Cryptography.SHA256]::Create()
        $actual = [BitConverter]::ToString($sha.ComputeHash([IO.File]::ReadAllBytes($new))) -replace '-'
        if ($actual -ne $expected) {
            throw 'The download is damaged. Please run the command again.'
        }

        # A running ClipLite is asked to close, so it can finish what it is writing.
        $running = @(Get-Process ClipLite -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe })
        if ($running) {
            Write-Host 'Closing the running ClipLite...'
            Start-Process $exe -ArgumentList '--exit' -Wait
            $running | Wait-Process -Timeout 15 -ErrorAction SilentlyContinue
            if (@($running | Where-Object { -not $_.HasExited })) {
                throw 'ClipLite is still running. Quit it from its tray icon, then run this again.'
            }
        }
        Move-Item $new $exe -Force
    } finally {
        if (Test-Path $new) { Remove-Item $new -Force }
    }

    $link = (New-Object -ComObject WScript.Shell).CreateShortcut(
        (Join-Path ([Environment]::GetFolderPath('Programs')) 'ClipLite.lnk'))
    $link.TargetPath = $exe
    $link.WorkingDirectory = $dir
    $link.IconLocation = "$exe,0"
    $link.Description = 'ClipLite'
    $link.Save()

    if ($first) { Start-Process $exe -ArgumentList '--open' } else { Start-Process $exe }
    Write-Host 'ClipLite is installed and running. Find it in the tray or the Start Menu.' -ForegroundColor Green
}
