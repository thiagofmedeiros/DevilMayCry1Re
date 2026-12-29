# Makes the sharper textures of DevilMayCry1Re ahead of time, with a large AI model (HAT-L) on an NVIDIA card.
# What it needs goes into one folder the first time; nothing is installed on the system:
#
#   <Dir>\python    portable Python (the embeddable package) with PyTorch for CUDA
#   <Dir>\models    the model, 4xNomos8kHAT-L_otf
#
# Run by "Build sharper textures..." in the launcher:
#   powershell -NoProfile -ExecutionPolicy Bypass -File build_textures.ps1 -Dir <ai>\textures -Game <game> -Textures <textures>
# It can be stopped and run again: finished steps and finished textures are skipped.
param([Parameter(Mandatory = $true)][string]$Dir,
      [Parameter(Mandatory = $true)][string]$Game,
      [Parameter(Mandatory = $true)][string]$Textures,
      [switch]$NoPause)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
$Host.UI.RawUI.WindowTitle = 'DevilMayCry1Re - building sharper textures'

$PythonVersion = '3.14.9'
$Packages = 'torch==2.16.0', 'torchvision', 'numpy>=2.5', 'scipy>=1.18', 'safetensors>=0.8', 'spandrel'
$Torch = 'https://download.pytorch.org/whl/cu132'
$ModelName = '4xNomos8kHAT-L_otf.safetensors'
$ModelUrl = "https://github.com/Phhofm/models/releases/download/4xNomos8kHAT-L_otf/$ModelName"
$ModelHash = '80FBB305D7BDCDC00EF0281F2180D2D7FDB2B573C7C159755957B4F32C7BD0BF'

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }
function Fetch($url, $file) {
    # curl.exe (part of Windows 10 and 11) resumes and is much faster than Invoke-WebRequest
    & curl.exe -L --fail --retry 5 --retry-delay 5 -C - -o "$file.part" $url
    if ($LASTEXITCODE -ne 0) { throw "download failed: $url" }
    Move-Item -Force "$file.part" $file
}
function Finish($code) {
    if (-not $NoPause) { Read-Host 'Press Enter to close' | Out-Null }
    exit $code
}

$one = New-Object System.Threading.Mutex($false, 'DevilMayCry1Re-textures')
$mine = $false
try { $mine = $one.WaitOne(0) } catch [System.Threading.AbandonedMutexException] { $mine = $true }
if (-not $mine) {
    Write-Host 'The textures are already being built in another window.' -ForegroundColor Yellow
    Finish 1
}

try {
    $tools = Join-Path (Split-Path $PSScriptRoot) 'tools'
    New-Item -ItemType Directory -Force $Dir | Out-Null
    $Dir = (Resolve-Path $Dir).Path
    $python = Join-Path $Dir 'python'
    $py = Join-Path $python 'python.exe'
    $ready = Join-Path $Dir 'ready.txt'  # which versions are installed, once all of them are
    $versions = "$PythonVersion $Packages"

    Step 'Checking the graphics card'
    if (-not (Get-Command nvidia-smi -ErrorAction SilentlyContinue)) {
        throw 'no NVIDIA driver was found. Building the textures needs an NVIDIA graphics card. The game can still make sharper textures while you play.'
    }
    & nvidia-smi --query-gpu=name,memory.total --format=csv,noheader

    if (-not (Test-Path $ready) -or (Get-Content -Raw $ready).Trim() -ne $versions) {
        Step "Portable Python $PythonVersion"
        if (Test-Path $python) { Remove-Item -Recurse -Force $python }  # half installed, or an older version
        $zip = Join-Path $Dir 'python.zip'
        Fetch "https://www.python.org/ftp/python/$PythonVersion/python-$PythonVersion-embed-amd64.zip" $zip
        Expand-Archive -Force $zip $python
        Remove-Item $zip
        # the embeddable package ignores site-packages until "import site" is enabled
        $pth = Get-ChildItem $python -Filter 'python*._pth' | Select-Object -First 1
        (Get-Content $pth.FullName) -replace '^#\s*import site', 'import site' | Set-Content $pth.FullName
        $pip = Join-Path $Dir 'get-pip.py'
        Fetch 'https://bootstrap.pypa.io/get-pip.py' $pip
        & $py $pip --no-warn-script-location
        if ($LASTEXITCODE -ne 0) { throw 'pip could not be installed' }
        Remove-Item $pip

        Step 'PyTorch and the other packages (about 2.5 GB)'
        & $py -m pip install --no-warn-script-location --default-timeout=300 --retries 10 --extra-index-url $Torch @Packages
        if ($LASTEXITCODE -ne 0) { throw 'the packages could not be installed' }
        Set-Content $ready $versions
    }

    $models = Join-Path $Dir 'models'
    $model = Join-Path $models $ModelName
    if (-not (Test-Path $model)) {
        Step 'The AI model (165 MB)'
        New-Item -ItemType Directory -Force $models | Out-Null
        $new = Join-Path $models 'download'
        Fetch $ModelUrl $new
        if ((Get-FileHash $new).Hash -ne $ModelHash) {
            Remove-Item $new
            throw 'the AI model did not arrive complete'
        }
        Move-Item $new $model
    }

    Step 'Making the textures. Closing this window stops it; what is finished is kept'
    & $py -c "import sys, torch; sys.exit(not torch.cuda.is_available())"
    if ($LASTEXITCODE -ne 0) { throw 'PyTorch cannot use the graphics card. Update the NVIDIA driver and try again.' }
    # with a limit, so that the other programs of the PC keep their memory
    & $py -u (Join-Path $tools 'memory_guard.py') 8 $py -u (Join-Path $tools 'make_textures.py') $Game $Textures $model
    if ($LASTEXITCODE -in 98, 99) { throw 'the PC does not have enough free memory. Close other programs and try again.' }
    if ($LASTEXITCODE -ne 0) { throw 'the textures could not all be made; see the message above.' }

    Write-Host ''
    Write-Host 'The sharper textures are ready. Tick "Sharper textures and health bar" in the launcher and play.' -ForegroundColor Green
    Finish 0
}
catch {
    Write-Host ''
    Write-Host "Stopped: $_" -ForegroundColor Red
    Write-Host 'Press "Build sharper textures..." in the launcher again to continue where it stopped.'
    Finish 1
}
