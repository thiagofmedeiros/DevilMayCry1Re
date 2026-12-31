# Downloads the 4K movies of DevilMayCry1Re, already made, as mods/movies/movies.pack.
#
# Run by "Download 4K movies..." in the launcher:
#   powershell -NoProfile -ExecutionPolicy Bypass -File download_movies.ps1 -Movies <mods\movies>
# It can be stopped and run again: the download continues where it stopped.
#
# After uploading a new pack, change these three: the id is in the file's Google Drive link, the hash is Get-FileHash's.
param([Parameter(Mandatory = $true)][string]$Movies,
      [switch]$NoPause)

$PackId = '1pa4XILDOXFVucBgQL_8w73_TISA5TT7E'
$PackSize = 2651927309
$PackHash = '9E920150EA95360596FC5FE6854687550848BDF81BBF7C6889C4EF1584CF3336'

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Host.UI.RawUI.WindowTitle = 'DevilMayCry1Re - downloading the 4K movies'
# "confirm" answers the page that says the file is too large for Google's virus scan
$Url = "https://drive.usercontent.google.com/download?id=$PackId&export=download&confirm=t"

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }
function Finish($code) {
    if (-not $NoPause) { Read-Host 'Press Enter to close' | Out-Null }
    exit $code
}
function Size($file) { if (Test-Path -LiteralPath $file) { (Get-Item -LiteralPath $file).Length } else { 0 } }
function IsPack($file) {  # its first bytes: see game/movie_pack.h
    $stream = [IO.File]::OpenRead($file)
    try {
        $mark = New-Object byte[] 8
        return $stream.Read($mark, 0, 8) -eq 8 -and [Text.Encoding]::ASCII.GetString($mark) -eq 'DMC1MOV1'
    } finally { $stream.Dispose() }
}
function IsRight($file) { (Size $file) -eq $PackSize -and (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $PackHash }

$one = New-Object System.Threading.Mutex($false, 'DevilMayCry1Re-movies')
$mine = $false
try { $mine = $one.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $mine = $true }
if (-not $mine) {
    Write-Host 'The movies are already being downloaded in another window.' -ForegroundColor Yellow
    Finish 1
}

try {
    [IO.Directory]::CreateDirectory($Movies) | Out-Null
    $Movies = (Resolve-Path -LiteralPath $Movies).ProviderPath
    $pack = Join-Path $Movies 'movies.pack'
    $part = Join-Path $Movies 'movies.pack.part'

    if (IsRight $pack) {
        Write-Host 'You already have these movies. Choose "SeedVR2" under Movies in the launcher and play.' -ForegroundColor Green
        Finish 0
    }

    # an error page saved in place of the pack, or something else entirely
    $have = Size $part
    if ($have -gt $PackSize -or ($have -gt 0 -and -not (IsPack $part))) { Remove-Item -LiteralPath $part }

    $free = (New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($Movies))).AvailableFreeSpace
    $need = $PackSize - (Size $part) + 200MB
    if ($free -lt $need) { throw ('not enough disk space: {0:N1} GB must be free, there are {1:N1} GB.' -f ($need / 1GB), ($free / 1GB)) }

    Step ('Downloading {0:N1} GB. Closing this window stops it; the next time it continues' -f ($PackSize / 1GB))
    $failures = 0
    while ((Size $part) -lt $PackSize) {
        $before = Size $part
        # curl.exe is part of Windows 10 and 11. Not its own --retry: that starts again from where this run began.
        & curl.exe -L --fail --connect-timeout 30 --speed-limit 1000 --speed-time 60 -C - -o $part $Url
        $code = $LASTEXITCODE
        if ((Size $part) -gt 0 -and -not (IsPack $part)) {
            Remove-Item -LiteralPath $part
            throw 'Google Drive did not send the file. It limits how often a file is downloaded in a day: try again tomorrow.'
        }
        if ((Size $part) -ge $PackSize) { break }
        if ((Size $part) -gt $before) { $failures = 0 } else { $failures++ }
        if ($failures -ge 5) { throw "the download failed (curl error $code). Check the internet connection, or try again tomorrow: Google Drive limits downloads per day." }
        Write-Host 'The connection was lost. Continuing...' -ForegroundColor Yellow
        Start-Sleep 5
    }

    Step 'Checking the download'
    if (-not (IsRight $part)) {
        Remove-Item -LiteralPath $part
        throw 'the file is damaged, or it was replaced by another one. It was deleted; try again.'
    }

    # movies built on this PC took hours: they are put aside, not deleted
    if (Test-Path -LiteralPath $pack) {
        $old = 'movies-before-{0:yyyyMMdd-HHmmss}.pack' -f (Get-Date)
        try { Rename-Item -LiteralPath $pack -NewName $old }
        catch { throw 'movies.pack is in use. Close the game and the movie builder, then start this again: the download is kept.' }
        Write-Host "The movies you had are now in $old. Delete that file if you do not need them."
    }
    Move-Item -LiteralPath $part -Destination $pack

    Write-Host ''
    Write-Host 'The 4K movies are ready. Choose "SeedVR2" under Movies in the launcher and play.' -ForegroundColor Green
    Finish 0
}
catch {
    Write-Host ''
    Write-Host "Stopped: $_" -ForegroundColor Red
    Write-Host 'Press "Download 4K movies..." in the launcher again to continue.'
    Finish 1
}
