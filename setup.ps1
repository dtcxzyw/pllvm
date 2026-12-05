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

# Variables exported by vcvars64.bat that the clang driver and lld-link need
# when pllvm invokes them outside a Visual Studio developer prompt.
$MSVCEnvironmentNames = @(
    "INCLUDE", "LIB", "LIBPATH", "VCINSTALLDIR", "VCToolsInstallDir",
    "WindowsSdkDir", "WindowsSDKVersion", "UCRTVersion")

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

function Install-GTest([string]$Clang, [string]$ClangXX,
                       [string]$MSVCRuntime = "") {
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
    $CmakeArgs = @(
        "-S", $Sources,
        "-B", $Build,
        "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_COMPILER=$Clang",
        "-DCMAKE_CXX_COMPILER=$ClangXX",
        "-DCMAKE_INSTALL_PREFIX=$Destination",
        "-DBUILD_GMOCK=OFF",
        "-DINSTALL_GTEST=ON")
    if ($MSVCRuntime) {
        $CmakeArgs += "-DCMAKE_MSVC_RUNTIME_LIBRARY=$MSVCRuntime"
    }
    & cmake @CmakeArgs | Out-Host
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

function Install-LLVMDevelopmentDependencies([string]$Prefix,
                                             [string]$VisualStudio) {
    $ExportsPath = Join-Path $Prefix "lib\cmake\llvm\LLVMExports.cmake"
    if (-not (Test-Path $ExportsPath)) {
        return
    }
    $Exports = Get-Content -Raw $ExportsPath

    if ($Exports -match 'DIASDK::Diaguids') {
        if (-not $env:MSVC_DIA_SDK_DIR -and $VisualStudio) {
            $Candidate = Join-Path $VisualStudio "DIA SDK"
            if (Test-Path (Join-Path $Candidate "include\dia2.h")) {
                $env:MSVC_DIA_SDK_DIR = $Candidate
                $env:VSINSTALLDIR = "$VisualStudio\"
            }
        }
        if (-not $env:MSVC_DIA_SDK_DIR -or
            -not (Test-Path (Join-Path $env:MSVC_DIA_SDK_DIR "include\dia2.h"))) {
            Stop-Setup "LLVM requires the Visual Studio DIA SDK; install the C++ workload or set MSVC_DIA_SDK_DIR."
        }
    }

    $Packages = @()
    $Triplet = "x64-windows-static"
    if ($Exports -match 'ZLIB::ZLIB') {
        $Packages += "zlib:$Triplet"
    }
    if ($Exports -match 'zstd::libzstd_static') {
        $Packages += "zstd:$Triplet"
    }
    if (-not $Packages) {
        return
    }

    $VcpkgRoot = $env:VCPKG_INSTALLATION_ROOT
    if (-not $VcpkgRoot) {
        $VcpkgRoot = $env:VCPKG_ROOT
    }
    if (-not $VcpkgRoot) {
        $VcpkgRoot = "C:\vcpkg"
    }
    $Vcpkg = Join-Path $VcpkgRoot "vcpkg.exe"
    if (-not (Test-Path $Vcpkg)) {
        $Command = Get-Command vcpkg.exe -ErrorAction SilentlyContinue
        if ($Command) {
            $Vcpkg = $Command.Source
            $VcpkgRoot = Split-Path -Parent $Vcpkg
        }
    }
    if (-not (Test-Path $Vcpkg)) {
        Stop-Setup "LLVM requires zlib and zstd. Install vcpkg and rerun setup.ps1, or pass a toolchain that provides both."
    }

    if ($VisualStudio) {
        $env:VCPKG_VISUAL_STUDIO_PATH = $VisualStudio
    }
    Write-Log "Installing LLVM build dependencies"
    & $Vcpkg install @Packages --clean-after-build | Out-Host
    if ($LASTEXITCODE -ne 0) {
        Stop-Setup "vcpkg install failed"
    }
    $VcpkgToolchain = Join-Path $VcpkgRoot "scripts\buildsystems\vcpkg.cmake"
    if (-not (Test-Path $VcpkgToolchain)) {
        Stop-Setup "vcpkg toolchain file not found at $VcpkgToolchain"
    }
    # Select the static triplet before vcpkg chooses its default prefix.
    $Toolchain = Join-Path $Root "work\vcpkg-toolchain.cmake"
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Toolchain) | Out-Null
    $Content = @(
        "set(VCPKG_TARGET_TRIPLET `"$Triplet`" CACHE STRING `"`" FORCE)",
        "include(`"$($VcpkgToolchain -replace '\\', '/')`")"
    ) -join "`n"
    Set-Content -Path $Toolchain -Value $Content -Encoding ASCII
    $env:CMAKE_TOOLCHAIN_FILE = $Toolchain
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

function Import-MSVCSEnvironment([string]$VisualStudio) {
    if (-not $VisualStudio) {
        return
    }
    $VcVars = Join-Path $VisualStudio "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $VcVars)) {
        Write-Warning "vcvars64.bat was not found under $VisualStudio; tests that link native executables may not find the MSVC libraries."
        return
    }
    Write-Log "Initializing the MSVC environment"
    # Start cmd directly so PowerShell does not re-quote the batch path. `call`
    # keeps the quoted path with spaces a single argument.
    $StartInfo = New-Object System.Diagnostics.ProcessStartInfo
    $StartInfo.FileName = $env:ComSpec
    if (-not $StartInfo.FileName) {
        $StartInfo.FileName = "cmd.exe"
    }
    $StartInfo.Arguments = "/d /c call `"$VcVars`" >nul 2>&1 && set"
    $StartInfo.UseShellExecute = $false
    $StartInfo.RedirectStandardOutput = $true
    $StartInfo.CreateNoWindow = $true
    $Process = [System.Diagnostics.Process]::Start($StartInfo)
    $Output = $Process.StandardOutput.ReadToEnd()
    $Process.WaitForExit()
    if ($Process.ExitCode -ne 0) {
        Stop-Setup "vcvars64.bat failed with exit code $($Process.ExitCode)"
    }
    foreach ($Line in ($Output -split "`r?`n")) {
        $Parts = $Line -split "=", 2
        if ($Parts.Count -ne 2) {
            continue
        }
        if ($MSVCEnvironmentNames -contains $Parts[0]) {
            Set-Item -Path "Env:$($Parts[0])" -Value $Parts[1]
        }
    }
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

# Match GoogleTest to the runtime that LLVMConfig installs for consumers.
$MSVCRuntime = ""
$LLVMConfig = Join-Path $LLVMPrefix "lib\cmake\llvm\LLVMConfig.cmake"
if (Test-Path $LLVMConfig) {
    $LLVMConfigText = Get-Content -Raw $LLVMConfig
    if ($LLVMConfigText -match 'set\(CMAKE_MSVC_RUNTIME_LIBRARY ([^)]+)\)') {
        $MSVCRuntime = $Matches[1].Trim()
    }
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
Import-MSVCSEnvironment $VisualStudio

Install-BuildTools
# Install-BuildTools refreshes PATH from the persisted environment, so add the
# LLVM binaries and the toolchain runtime back before building GoogleTest.
$env:Path = "$LLVMBin;$env:Path"
if ($LLVMRuntimeBin) {
    $env:Path = "$LLVMRuntimeBin;$env:Path"
}
Install-LLVMDevelopmentDependencies $LLVMPrefix $VisualStudio
$GTestRoot = Install-GTest $Clang $ClangXX $MSVCRuntime

Write-Log "Configuring the environment"
[Environment]::SetEnvironmentVariable("PLLVM_LLVM_PREFIX", $LLVMPrefix, "User")
$env:PLLVM_LLVM_PREFIX = $LLVMPrefix
foreach ($Name in $MSVCEnvironmentNames) {
    $Value = [Environment]::GetEnvironmentVariable($Name)
    if ($Value) {
        [Environment]::SetEnvironmentVariable($Name, $Value, "User")
    }
}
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
    if ($env:MSVC_DIA_SDK_DIR) {
        $Lines += "MSVC_DIA_SDK_DIR=$env:MSVC_DIA_SDK_DIR"
    }
    if ($env:VSINSTALLDIR) {
        $Lines += "VSINSTALLDIR=$env:VSINSTALLDIR"
    }
    if ($env:CMAKE_TOOLCHAIN_FILE) {
        $Lines += "CMAKE_TOOLCHAIN_FILE=$env:CMAKE_TOOLCHAIN_FILE"
    }
    $Lines += "PLLVM_GTEST_ROOT=$GTestRoot"
    foreach ($Name in $MSVCEnvironmentNames) {
        $Value = [Environment]::GetEnvironmentVariable($Name)
        if ($Value) {
            $Lines += "$Name=$Value"
        }
    }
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
  CMAKE_TOOLCHAIN_FILE=$env:CMAKE_TOOLCHAIN_FILE
  MSVC_DIA_SDK_DIR=$env:MSVC_DIA_SDK_DIR

Open a new terminal so PATH and the environment variables take effect, then:
  cmake --preset dev
  cmake --build --preset dev --parallel
  ctest --preset dev
  cmake --build --preset dev --target check-pllvm
"@
