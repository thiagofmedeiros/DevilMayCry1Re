# Downloads the best sharper textures of DevilMayCry1Re, already made, and puts them into the textures folder.
#
# Run by "Download best textures..." in the launcher:
#   powershell -NoProfile -ExecutionPolicy Bypass -File download_textures.ps1 -Textures <textures>
# It can be stopped and run again: the download continues where it stopped.
#
# After uploading a new pack, change these three: the id is in the file's Google Drive link, the hash is Get-FileHash's.
param([Parameter(Mandatory = $true)][string]$Textures,
      [switch]$NoPause)

$PackId = '16IOFIdBt6OG5jtxYny2QLHVa4lEcwqD3'
$PackSize = 3913061363
$PackHash = 'C7A8C5F8F6605D90D335431CC596D5ABA21F256DA4EC3825582D3E2EC87A23FA'

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Host.UI.RawUI.WindowTitle = 'DevilMayCry1Re - downloading the best textures'
# "confirm" answers the page that says the file is too large for Google's virus scan
$Url = "https://drive.usercontent.google.com/download?id=$PackId&export=download&confirm=t"

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }
function Finish($code) {
    if (-not $NoPause) { Read-Host 'Press Enter to close' | Out-Null }
    exit $code
}
function Size($file) { if (Test-Path -LiteralPath $file) { (Get-Item -LiteralPath $file).Length } else { 0 } }
function IsZip($file) {
    $stream = [IO.File]::OpenRead($file)
    try { return $stream.ReadByte() -eq 0x50 -and $stream.ReadByte() -eq 0x4B } finally { $stream.Dispose() }
}

# the same one as build_textures.ps1: both write into this folder
$one = New-Object System.Threading.Mutex($false, 'DevilMayCry1Re-textures')
$mine = $false
try { $mine = $one.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $mine = $true }
if (-not $mine) {
    Write-Host 'The textures are already being downloaded or built in another window.' -ForegroundColor Yellow
    Finish 1
}

try {
    [IO.Directory]::CreateDirectory($Textures) | Out-Null
    $Textures = (Resolve-Path -LiteralPath $Textures).ProviderPath
    $pack = Join-Path $Textures 'download.zip.part'

    # an error page saved in place of the pack, or something else entirely
    $have = Size $pack
    if ($have -gt $PackSize -or ($have -gt 0 -and -not (IsZip $pack))) { Remove-Item -LiteralPath $pack }

    $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Textures))).AvailableFreeSpace
    $need = 2 * $PackSize - (Size $pack) + 200MB  # the pack and what comes out of it
    if ($free -lt $need) { throw ('not enough disk space: {0:N1} GB must be free, there are {1:N1} GB.' -f ($need / 1GB), ($free / 1GB)) }

    Step ('Downloading {0:N1} GB. Closing this window stops it; the next time it continues' -f ($PackSize / 1GB))
    $failures = 0
    while ((Size $pack) -lt $PackSize) {
        $before = Size $pack
        # curl.exe is part of Windows 10 and 11. Not its own --retry: that starts again from where this run began.
        & curl.exe -L --fail --connect-timeout 30 --speed-limit 1000 --speed-time 60 -C - -o $pack $Url
        $code = $LASTEXITCODE
        if ((Size $pack) -gt 0 -and -not (IsZip $pack)) {
            Remove-Item -LiteralPath $pack
            throw 'Google Drive did not send the file. It limits how often a file is downloaded in a day: try again tomorrow.'
        }
        if ((Size $pack) -ge $PackSize) { break }
        if ((Size $pack) -gt $before) { $failures = 0 } else { $failures++ }
        if ($failures -ge 5) { throw "the download failed (curl error $code). Check the internet connection, or try again tomorrow: Google Drive limits downloads per day." }
        Write-Host 'The connection was lost. Continuing...' -ForegroundColor Yellow
        Start-Sleep 5
    }

    Step 'Checking the download'
    if ((Get-FileHash -LiteralPath $pack -Algorithm SHA256).Hash -ne $PackHash) {
        Remove-Item -LiteralPath $pack
        throw 'the file is damaged, or it was replaced by another one. It was deleted; try again.'
    }

    Step 'Unpacking the textures'
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($pack)
    $count = 0
    try {
        foreach ($entry in $zip.Entries) {
            if ($entry.FullName -notmatch '^textures/[0-9a-f]{32}\.htx$') { continue }
            # under another name first, so that stopping never leaves half a texture
            $file = Join-Path $Textures $entry.Name
            [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, "$file.part", $true)
            Move-Item -Force -LiteralPath "$file.part" -Destination $file
            $count++
        }
    }
    finally { $zip.Dispose() }
    Remove-Item -LiteralPath $pack

    Write-Host ''
    Write-Host "$count textures are ready. Tick `"Sharper textures and health bar`" in the launcher and play." -ForegroundColor Green
    Finish 0
}
catch {
    Write-Host ''
    Write-Host "Stopped: $_" -ForegroundColor Red
    Write-Host 'Press "Download best textures..." in the launcher again to continue.'
    Finish 1
}
