<#
.SYNOPSIS
  Build ModbusMasterWithEthernet from the command line (no CubeIDE GUI).

.DESCRIPTION
  - Finds the newest GNU Tools for STM32 + make bundled with STM32CubeIDE.
  - Runs the CubeIDE-generated makefile in ModbusMasterWithEthernet/<Config>.
  - Prints FLASH/RAM usage against the linker script limits.
  - Lint pass: compiles Core/Src/*.c with -fsyntax-only -Wall -Wextra
    (vendor code in Drivers/ and Middlewares/ is not linted).

  Exit code 0 = build OK (and, with -Strict, no lint warnings).

.EXAMPLE
  .\tools\build.ps1              # incremental build + lint
  .\tools\build.ps1 -Clean       # clean build
  .\tools\build.ps1 -NoLint -Strict
#>
[CmdletBinding()]
param(
    [switch]$Clean,
    [switch]$NoLint,
    [switch]$Strict,                 # lint warnings fail the build
    [string]$Config = 'Debug',
    [string]$CubeIdeRoot = $(if ($env:CUBEIDE_ROOT) { $env:CUBEIDE_ROOT } else { 'C:\ST\STM32CubeIDE_1.11.0\STM32CubeIDE' }),
    [int]$Jobs = [Environment]::ProcessorCount
)

$ErrorActionPreference = 'Stop'
$repo    = Split-Path -Parent $PSScriptRoot
$project = Join-Path $repo 'ModbusMasterWithEthernet'
$buildDir = Join-Path $project $Config
$elf     = Join-Path $buildDir 'ModbusMasterWithEthernet.elf'
$ldFile  = Join-Path $project 'STM32F303CCTX_FLASH.ld'

function Find-ToolDir([string]$pattern, [string]$exe) {
    $dirs = Get-ChildItem (Join-Path $CubeIdeRoot 'plugins') -Directory -Filter $pattern -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending
    foreach ($d in $dirs) {
        $bin = Join-Path $d.FullName 'tools\bin'
        if (Test-Path (Join-Path $bin $exe)) { return $bin }
    }
    throw "Nie znaleziono $exe w $CubeIdeRoot\plugins\$pattern (ustaw CUBEIDE_ROOT)."
}

$gccBin  = Find-ToolDir 'com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*' 'arm-none-eabi-gcc.exe'
$makeBin = Find-ToolDir 'com.st.stm32cube.ide.mcu.externaltools.make.*' 'make.exe'
$env:PATH = "$gccBin;$makeBin;$env:PATH"
Write-Host "Toolchain: $gccBin"

if (-not (Test-Path (Join-Path $buildDir 'makefile'))) {
    throw "Brak $buildDir\makefile. Pliki make generuje CubeIDE (katalog $Config jest w .gitignore): zbuduj raz w IDE albo przejdz na CMake (etap E3)."
}

# CubeIDE lists sources explicitly in its generated subdir.mk (compile) and
# objects.list (link) and refreshes them only when it builds. Add Core/Src
# files it has not seen yet, so a new module builds from the CLI too (the IDE
# rewrites both files anyway).
$subdirMk = Join-Path $buildDir 'Core\Src\subdir.mk'
$objList  = Join-Path $buildDir 'objects.list'
if ((Test-Path $subdirMk) -and (Test-Path $objList)) {
    $mk = Get-Content $subdirMk -Raw
    $ol = Get-Content $objList -Raw
    foreach ($f in Get-ChildItem (Join-Path $project 'Core\Src') -Filter *.c) {
        $b = $f.BaseName
        if ($mk -notmatch [regex]::Escape("../Core/Src/$($f.Name)")) {
            Add-Content -Path $subdirMk -Encoding ascii -Value "`nC_SRCS += ../Core/Src/$b.c`nOBJS += ./Core/Src/$b.o`nC_DEPS += ./Core/Src/$b.d"
            Write-Host "subdir.mk: added Core/Src/$($f.Name) (not yet seen by CubeIDE)"
        }
        if ($ol -notmatch [regex]::Escape("./Core/Src/$b.o")) {
            Add-Content -Path $objList -Encoding ascii -Value "`"./Core/Src/$b.o`""
            Write-Host "objects.list: added Core/Src/$b.o"
        }
    }
}

# The same staleness for preprocessor symbols: the generated subdir.mk files
# carry the -D flags of the last IDE build. Bring STM32_THREAD_SAFE_STRATEGY
# in line with .cproject; a change needs a clean build, since make does not
# track flags.
$cproject = Join-Path $project '.cproject'
if (Test-Path $cproject) {
    $m = [regex]::Match((Get-Content $cproject -Raw), 'STM32_THREAD_SAFE_STRATEGY=(\d)')
    if ($m.Success) {
        $want = $m.Value
        foreach ($f in Get-ChildItem $buildDir -Recurse -Filter subdir.mk) {
            $t = Get-Content $f.FullName -Raw
            $u = $t -replace 'STM32_THREAD_SAFE_STRATEGY=\d', $want
            if ($u -ne $t) {
                [IO.File]::WriteAllText($f.FullName, $u)
                $Clean = $true
            }
        }
        if ($Clean) { Write-Host "subdir.mk: synced $want from .cproject (clean build)" }
    }
}

# ---------------------------------------------------------------- build
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $buildDir
try {
    if ($Clean) { & make clean | Out-Null }
    $log = & make "-j$Jobs" all 2>&1 | ForEach-Object { "$_" }
    $rc = $LASTEXITCODE
} finally { Pop-Location }
$sw.Stop()

$diag = $log | Select-String -Pattern ':\d+:\d+: (warning|error):'
$diag | ForEach-Object { Write-Host $_.Line -ForegroundColor Yellow }
if ($rc -ne 0) {
    $log | Select-Object -Last 30 | ForEach-Object { Write-Host $_ }
    Write-Host ("BUILD FAILED ({0:N1} s)" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Red
    exit 1
}
Write-Host ("BUILD OK ({0:N1} s), compiler diagnostics: {1}" -f $sw.Elapsed.TotalSeconds, @($diag).Count) -ForegroundColor Green

# ---------------------------------------------------------------- memory report
$ld = Get-Content $ldFile -Raw
function Get-RegionKB([string]$name) {
    if ($ld -match "(?m)^\s*$name\s*\([^)]*\)\s*:\s*ORIGIN\s*=\s*\S+,\s*LENGTH\s*=\s*(\d+)K") { return [int]$Matches[1] }
    return $null
}
$flashKB = Get-RegionKB 'FLASH'; $ramKB = Get-RegionKB 'RAM'; $ccmKB = Get-RegionKB 'CCMRAM'
# Per section, by run address: 0x08.. FLASH, 0x20.. RAM, 0x10.. CCMRAM.
# Initialised RAM/CCM sections (.data, .ccmram) also occupy FLASH (load image).
$flashUsed = 0; $ramUsed = 0; $ccmUsed = 0
foreach ($line in (& arm-none-eabi-size -A $elf)) {
    if ($line -notmatch '^(\.\S+)\s+(\d+)\s+(\d+)') { continue }
    $sec = $Matches[1]; $sz = [int64]$Matches[2]; $addr = [int64]$Matches[3]
    if     ($addr -ge 0x08000000 -and $addr -lt 0x10000000) { $flashUsed += $sz }
    elseif ($addr -ge 0x20000000 -and $addr -lt 0x30000000) { $ramUsed += $sz; if ($sec -eq '.data') { $flashUsed += $sz } }
    elseif ($addr -ge 0x10000000 -and $addr -lt 0x20000000) { $ccmUsed += $sz; if ($sec -eq '.ccmram') { $flashUsed += $sz } }
}
"{0,-6} {1,8:N0} B / {2,4} KB  ({3,5:N1} %)" -f 'FLASH', $flashUsed, $flashKB, (100.0 * $flashUsed / ($flashKB * 1024)) | Write-Host
"{0,-6} {1,8:N0} B / {2,4} KB  ({3,5:N1} %)  [static; FreeRTOS heap included in bss]" -f 'RAM', $ramUsed, $ramKB, (100.0 * $ramUsed / ($ramKB * 1024)) | Write-Host
if ($ccmKB) {
    "{0,-6} {1,8:N0} B / {2,4} KB  ({3,5:N1} %)  [CPU-only: no DMA]" -f 'CCMRAM', $ccmUsed, $ccmKB, (100.0 * $ccmUsed / ($ccmKB * 1024)) | Write-Host
}

# ---------------------------------------------------------------- lint (Core/Src only)
if ($NoLint) { exit 0 }
$inc = @('Core/Inc','Drivers/STM32F3xx_HAL_Driver/Inc','Drivers/STM32F3xx_HAL_Driver/Inc/Legacy',
         'Middlewares/Third_Party/FreeRTOS/Source/include','Middlewares/Third_Party/FreeRTOS/Source/CMSIS_RTOS_V2',
         'Middlewares/Third_Party/FreeRTOS/Source/portable/GCC/ARM_CM4F','Middlewares/Third_Party/LwIP/src/include',
         'Middlewares/Third_Party/LwIP/system','Middlewares/Third_Party/LwIP/system/arch',
         'Drivers/CMSIS/Device/ST/STM32F3xx/Include','Drivers/CMSIS/Include','Core/ThreadSafe') |
       ForEach-Object { "-I$project/$_" }
$common = @('-mcpu=cortex-m4','-mthumb','-mfpu=fpv4-sp-d16','-mfloat-abi=hard','-std=gnu11','--specs=nano.specs',
            '-DDEBUG','-DUSE_HAL_DRIVER','-DSTM32F303xC','-DSTM32_THREAD_SAFE_STRATEGY=1',
            '-fsyntax-only','-Wall','-Wextra','-Wshadow','-Wformat=2','-Wno-unused-parameter') + $inc

$lintWarn = @()
foreach ($src in Get-ChildItem (Join-Path $project 'Core/Src') -Filter *.c) {
    $out = & arm-none-eabi-gcc @common $src.FullName 2>&1 | ForEach-Object { "$_" }
    # only report diagnostics located in our own Core/ sources
    $lintWarn += $out | Where-Object { $_ -match '[\\/]Core[\\/](Src|Inc)[\\/][^:]+:\d+:\d+: (warning|error):' }
}
$lintWarn = $lintWarn | Sort-Object -Unique
$lintWarn | ForEach-Object { Write-Host ($_ -replace [regex]::Escape("$project\"), '') -ForegroundColor Yellow }
Write-Host ("LINT: {0} warning(s) in Core/ (-Wall -Wextra -Wshadow -Wformat=2)" -f @($lintWarn).Count)
if ($Strict -and @($lintWarn).Count -gt 0) { exit 2 }
exit 0
