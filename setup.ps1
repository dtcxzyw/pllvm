# Idempotent development environment setup for pllvm on Windows.
#
# MSVC (Visual Studio with the C++ workload) is expected to be installed. This
# script installs a matching LLVM/clang, CMake, Ninja, uv, the locked Python
# tooling, and a local GoogleTest for the unit tests.

#Requires -Version 5.1
[CmdletBinding()]
param(
    [string]$LLVMPrefix = "",
    [string]$LLVMInstallerUrl = "",
    [string]$LLVMArchiveUrl = "",
    [string]$LLVMArchiveSha256 = "",
    [switch]$SkipPython
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $Root

$LLVMVersion = $env:LLVM_VERSION
if (-not $LLVMVersion) {
    $VersionFile = Join-Path $Root "llvm-version.txt"
    if (Test-Path $VersionFile) {
        $LLVMVersion = ((Get-Content $VersionFile) |
            ForEach-Object { $_ -replace "#.*$", "" } |
            Out-String).Trim()
    }
}
if (-not $LLVMVersion) {
    $LLVMVersion = "24"
}
$LLVMChannel = $env:LLVM_CHANNEL
if (-not $LLVMChannel) {
    $LLVMChannel = "nightly"
}

function Write-Log([string]$Message) {
    Write-Host ""
    Write-Host "==> $Message" -ForegroundColor Cyan
}

function Stop-Setup([string]$Message) {
    Write-Host "error: $Message" -ForegroundColor Red
    exit 1
}

function Test-Command([string]$Name) {
    return [bool](Get-Command $Name -ErrorAction SilentlyContinue)
}

function Get-LLVMVersion([string]$Prefix) {
    if (-not $Prefix) {
        return $null
    }
    $Config = Join-Path $Prefix "bin\llvm-config.exe"
    if (-not (Test-Path $Config)) {
        $Config = Join-Path $Prefix "bin\llvm-config"
    }
    if (-not (Test-Path $Config)) {
        return $null
    }
    try {
        return (& $Config --version | Out-String).Trim()
    } catch {
        return $null
    }
}

function Test-LLVMVersion([string]$Version) {
    return $Version -and $Version.StartsWith("$LLVMVersion.")
}

function Find-LLVM() {
    $Candidates = New-Object System.Collections.Generic.List[string]
    if ($LLVMPrefix) {
        $Candidates.Add($LLVMPrefix)
    }
    if ($env:PLLVM_LLVM_PREFIX) {
        $Candidates.Add($env:PLLVM_LLVM_PREFIX)
    }
    if ($env:LLVM_PREFIX) {
        $Candidates.Add($env:LLVM_PREFIX)
    }
    $ConfigCommand = Get-Command llvm-config -ErrorAction SilentlyContinue
    if ($ConfigCommand) {
        $Bin = Split-Path -Parent $ConfigCommand.Source
        $Candidates.Add((Split-Path -Parent $Bin))
    }
    if ($env:LLVM_DIR) {
        $Dir = $env:LLVM_DIR -replace "/lib/cmake/llvm$", ""
        $Dir = $Dir -replace "\\lib\\cmake\\llvm$", ""
        $Candidates.Add($Dir)
    }
    if ($env:ProgramFiles) {
        $Candidates.Add((Join-Path $env:ProgramFiles "LLVM"))
    }
    if (${env:ProgramFiles(x86)}) {
        $Candidates.Add((Join-Path ${env:ProgramFiles(x86)} "LLVM"))
    }

    foreach ($Candidate in $Candidates) {
        if (-not $Candidate) {
            continue
        }
        $Version = Get-LLVMVersion $Candidate
        if (Test-LLVMVersion $Version) {
            return (Resolve-Path $Candidate).Path
        }
        if ($Version) {
            Write-Host "Found LLVM $Version at $Candidate (need $LLVMVersion)"
        }
    }
    return $null
}

function Install-LLVM() {
    $Installed = $null
    if ($LLVMInstallerUrl) {
        $Archive = Join-Path $Root "work\llvm-installer.msi"
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Archive) | Out-Null
        Write-Log "Downloading LLVM installer"
        Invoke-WebRequest -Uri $LLVMInstallerUrl -OutFile $Archive -UseBasicParsing
        Write-Log "Installing LLVM"
        $Process = Start-Process msiexec.exe -ArgumentList `
            @("/i", "`"$Archive`"", "/qn", "/norestart") -Wait -PassThru
        if ($Process.ExitCode -notin @(0, 1641, 3010)) {
            Stop-Setup "LLVM installer failed with exit code $($Process.ExitCode)"
        }
        $Installed = Find-LLVM
    } elseif (Test-Command winget) {
        Write-Log "Installing LLVM with winget"
        & winget install --id LLVM.LLVM --exact --silent `
            --accept-package-agreements --accept-source-agreements | Out-Host
        $Installed = Find-LLVM
    } elseif (Test-Command choco) {
        Write-Log "Installing LLVM with Chocolatey"
        & choco install llvm -y --no-progress | Out-Host
        $Installed = Find-LLVM
    } else {
        Stop-Setup "no package manager found; install LLVM $LLVMVersion and rerun with -LLVMPrefix"
    }

    if (-not $Installed) {
        Stop-Setup "LLVM $LLVMVersion development files were not found. Install the full LLVM development archive with -LLVMArchiveUrl, or pass -LLVMPrefix."
    }
    return $Installed
}

function Install-LLVMArchive() {
    $Destination = Join-Path $Root "work\llvm-$LLVMVersion"
    $Config = Get-ChildItem -Path $Destination -Filter llvm-config.exe `
        -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $Config) {
        $Archive = Join-Path $Root "work\llvm-archive"
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Archive) | Out-Null
        Write-Log "Downloading LLVM archive"
        Invoke-WebRequest -Uri $LLVMArchiveUrl -OutFile $Archive -UseBasicParsing
        if ($LLVMArchiveSha256) {
            $Actual = (Get-FileHash -Algorithm SHA256 $Archive).Hash.ToLower()
            if ($Actual -ne $LLVMArchiveSha256.ToLower()) {
                Stop-Setup "LLVM archive checksum mismatch: expected $LLVMArchiveSha256, got $Actual"
            }
        }
        if (-not (Test-Command tar)) {
            Stop-Setup "tar.exe is required to extract $LLVMArchiveUrl"
        }
        New-Item -ItemType Directory -Force -Path $Destination | Out-Null
        Write-Log "Extracting LLVM archive"
        & tar -xf $Archive -C $Destination | Out-Host
        if ($LASTEXITCODE -ne 0) {
            Stop-Setup "LLVM archive extraction failed"
        }
        Remove-Item -Force $Archive
        $Config = Get-ChildItem -Path $Destination -Filter llvm-config.exe `
            -Recurse -File -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    if (-not $Config) {
        Stop-Setup "llvm-config.exe not found in $Destination"
    }
    return (Split-Path -Parent (Split-Path -Parent $Config.FullName))
}

function Get-LLVMRuntimeBin([string]$Prefix) {
    # The Windows GNU toolchain keeps libc++ and its runtime DLLs in a sibling
    # sysroot directory.
    $Parent = Split-Path -Parent $Prefix
    $Candidates = @()
    if (Test-Path $Parent) {
        $Candidates = @(Get-ChildItem -Path $Parent -Directory `
            -ErrorAction SilentlyContinue |
            ForEach-Object { Join-Path $_.FullName "bin" })
    }
    foreach ($Candidate in @((Join-Path $Parent "bin")) + $Candidates) {
        if (Test-Path (Join-Path $Candidate "libc++.dll")) {
            return $Candidate
        }
    }
    return $null
}

function Install-BuildTools() {
    if (-not (Test-Command cmake)) {
        if (Test-Command winget) {
            Write-Log "Installing CMake"
            & winget install --id Kitware.CMake --exact --silent `
                --accept-package-agreements --accept-source-agreements | Out-Host
        } else {
            Stop-Setup "cmake is required; install it and rerun setup.ps1"
        }
    }
    if (-not (Test-Command ninja)) {
        if (Test-Command winget) {
            Write-Log "Installing Ninja"
            & winget install --id Ninja-build.Ninja --exact --silent `
                --accept-package-agreements --accept-source-agreements | Out-Host
        } else {
            Stop-Setup "ninja is required; install it and rerun setup.ps1"
        }
    }
    # Package managers update the machine or user PATH; refresh this process so
    # the rest of the setup can use the newly installed tools.
    $env:Path = (
        [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" +
        [Environment]::GetEnvironmentVariable("Path", "User"))
    if (-not (Test-Command cmake) -or -not (Test-Command ninja)) {
        Stop-Setup "cmake and ninja must be on PATH; open a new terminal and rerun setup.ps1"
    }
}

function Install-GTest([string]$Clang, [string]$ClangXX) {
    $Destination = Join-Path $Root "work\gtest"
    $Config = Join-Path $Destination "lib\cmake\GTest\GTestConfig.cmake"
    if (Test-Path $Config) {
        return $Destination
    }

    $Sources = Join-Path $Root "work\third_party\googletest"
    $SourceArchive = Join-Path $Root "work\third_party\googletest.zip"
    if (-not (Test-Path (Join-Path $Sources "CMakeLists.txt"))) {
        Write-Log "Downloading GoogleTest"
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $SourceArchive) | Out-Null
        Invoke-WebRequest -UseBasicParsing `
            -Uri "https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip" `
            -OutFile $SourceArchive
        Expand-Archive -Path $SourceArchive -DestinationPath (Split-Path -Parent $Sources) -Force
        $Extracted = Join-Path (Split-Path -Parent $Sources) "googletest-1.15.2"
        if (Test-Path $Sources) {
            Remove-Item -Recurse -Force $Sources
        }
        Move-Item $Extracted $Sources
    }

    Write-Log "Building GoogleTest"
    $Build = Join-Path $Root "work\third_party\googletest-build"
    & cmake -S $Sources -B $Build -G Ninja `
        "-DCMAKE_BUILD_TYPE=Release" `
        "-DCMAKE_C_COMPILER=$Clang" `
        "-DCMAKE_CXX_COMPILER=$ClangXX" `
        "-DCMAKE_INSTALL_PREFIX=$Destination" `
        "-DBUILD_GMOCK=OFF" "-DINSTALL_GTEST=ON" | Out-Host
    if ($LASTEXITCODE -ne 0) {
        Stop-Setup "GoogleTest configuration failed"
    }
    & cmake --build $Build | Out-Host
    if ($LASTEXITCODE -ne 0) {
        Stop-Setup "GoogleTest build failed"
    }
    & cmake --install $Build | Out-Host
    if ($LASTEXITCODE -ne 0) {
        Stop-Setup "GoogleTest install failed"
    }
    return $Destination
}

function Add-ToUserPath([string]$Directory) {
    $UserPath = [Environment]::GetEnvironmentVariable("Path", "User")
    if (-not $UserPath) {
        $UserPath = ""
    }
    $Entries = $UserPath.Split(";") | Where-Object { $_ }
    if ($Entries -notcontains $Directory) {
        $NewPath = (@($Entries) + $Directory) -join ";"
        [Environment]::SetEnvironmentVariable("Path", $NewPath, "User")
    }
    $env:Path = "$Directory;$env:Path"
}

Write-Log "Locating LLVM $LLVMVersion ($LLVMChannel channel)"
if ($LLVMArchiveUrl) {
    $LLVMPrefix = Install-LLVMArchive
} else {
    $LLVMPrefix = Find-LLVM
    if (-not $LLVMPrefix) {
        $LLVMPrefix = Install-LLVM
    }
}
$LLVMBin = Join-Path $LLVMPrefix "bin"
# The Windows GNU toolchain's llvm-config.exe needs libc++.dll and the
# other runtime DLLs from the sibling sysroot before it can report a
# version or run any other tool.
$LLVMRuntimeBin = Get-LLVMRuntimeBin $LLVMPrefix
if ($LLVMRuntimeBin) {
    $env:Path = "$LLVMRuntimeBin;$env:Path"
}
$ResolvedVersion = Get-LLVMVersion $LLVMPrefix
if (-not (Test-LLVMVersion $ResolvedVersion)) {
    Stop-Setup "LLVM $LLVMVersion is required, but $LLVMPrefix provides $ResolvedVersion"
}
$Clang = Join-Path $LLVMBin "clang.exe"
$ClangXX = Join-Path $LLVMBin "clang++.exe"
if (-not (Test-Path $Clang) -or -not (Test-Path $ClangXX)) {
    Stop-Setup "clang.exe and clang++.exe were not found under $LLVMBin"
}

$VSWhere = ""
if (${env:ProgramFiles(x86)}) {
    $VSWhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
}
if ($VSWhere -and (Test-Path $VSWhere)) {
    $VisualStudio = & $VSWhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath
    if (-not $VisualStudio) {
        Write-Warning "MSVC C++ tools were not detected; install the Visual Studio C++ workload."
    }
} else {
    Write-Warning "vswhere was not found; assuming MSVC is available."
}

Install-BuildTools
# Install-BuildTools refreshes PATH from the persisted environment, so add the
# LLVM binaries and the toolchain runtime back before building GoogleTest.
$env:Path = "$LLVMBin;$env:Path"
if ($LLVMRuntimeBin) {
    $env:Path = "$LLVMRuntimeBin;$env:Path"
}
$GTestRoot = Install-GTest $Clang $ClangXX

Write-Log "Configuring the environment"
[Environment]::SetEnvironmentVariable("PLLVM_LLVM_PREFIX", $LLVMPrefix, "User")
$env:PLLVM_LLVM_PREFIX = $LLVMPrefix
Add-ToUserPath $LLVMBin
if ($LLVMRuntimeBin) {
    Add-ToUserPath $LLVMRuntimeBin
}
if (Test-Path $GTestRoot) {
    [Environment]::SetEnvironmentVariable("PLLVM_GTEST_ROOT", $GTestRoot, "User")
    $env:PLLVM_GTEST_ROOT = $GTestRoot
}

if (-not (Test-Command uv)) {
    Write-Log "Installing uv"
    Invoke-RestMethod https://astral.sh/uv/install.ps1 | Invoke-Expression
    $UvBin = Join-Path $env:USERPROFILE ".local\bin"
    if (Test-Path (Join-Path $UvBin "uv.exe")) {
        Add-ToUserPath $UvBin
    } else {
        $env:Path = "$UvBin;$env:Path"
    }
}
if (-not (Test-Command uv)) {
    Stop-Setup "uv installation failed"
}

if (-not $SkipPython) {
    Write-Log "Syncing Python tooling"
    & uv sync --locked
    if ($LASTEXITCODE -ne 0) {
        Stop-Setup "uv sync failed"
    }
    if (Test-Path (Join-Path $Root ".git")) {
        Write-Log "Installing pre-commit hooks"
        & uv run pre-commit install
        if ($LASTEXITCODE -ne 0) {
            Stop-Setup "pre-commit install failed"
        }
    }
}

# Propagate the toolchain to later CI steps. Local shells pick it up from the
# user environment after the terminal is reopened.
if ($env:GITHUB_PATH) {
    $UvBin = Join-Path $env:USERPROFILE ".local\bin"
    [System.IO.File]::AppendAllText($env:GITHUB_PATH, "$LLVMBin`n")
    if ($LLVMRuntimeBin) {
        [System.IO.File]::AppendAllText($env:GITHUB_PATH, "$LLVMRuntimeBin`n")
    }
    if (Test-Path (Join-Path $UvBin "uv.exe")) {
        [System.IO.File]::AppendAllText($env:GITHUB_PATH, "$UvBin`n")
    }
}
if ($env:GITHUB_ENV) {
    $Lines = @("PLLVM_LLVM_PREFIX=$LLVMPrefix", "LLVM_DIR=$LLVMPrefix\lib\cmake\llvm",
        "Clang_DIR=$LLVMPrefix\lib\cmake\clang")
    if (Test-Path (Join-Path $LLVMPrefix "lib\cmake\mlir\MLIRConfig.cmake")) {
        $Lines += "MLIR_DIR=$LLVMPrefix\lib\cmake\mlir"
    }
    $Lines += "PLLVM_GTEST_ROOT=$GTestRoot"
    $Text = ($Lines -join "`n") + "`n"
    [System.IO.File]::AppendAllText($env:GITHUB_ENV, $Text)
}

Write-Log "Verifying toolchain"
& (Join-Path $LLVMBin "llvm-config.exe") --version
& $Clang --version | Select-Object -First 1
& $ClangXX --version | Select-Object -First 1
& "clang-format.exe" --version
cmake --version | Select-Object -First 1
ninja --version
uv --version

Write-Log "Setup complete"
Write-Host @"

LLVM ${LLVMVersion} (${LLVMChannel}): $LLVMPrefix
  PLLVM_LLVM_PREFIX=$LLVMPrefix
  PLLVM_GTEST_ROOT=$GTestRoot

Open a new terminal so PATH and the environment variables take effect, then:
  cmake --preset dev
  cmake --build --preset dev --parallel
  ctest --preset dev
  cmake --build --preset dev --target check-pllvm
"@
