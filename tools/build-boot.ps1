<#
.SYNOPSIS
  Build the bootloader (bootloader/boot.c + Core/Src/fw_image.c) into
  bootloader/build/boot.elf and boot.bin. It must fit in 4 KB (fw_image.h).

.EXAMPLE
  .\tools\build-boot.ps1
  # then, once per board, with ST-LINK:
  # STM32_Programmer_CLI -c port=SWD mode=UR -w bootloader\build\boot.elf -v -rst
#>
[CmdletBinding()]
param(
    [string]$CubeIdeRoot = $(if ($env:CUBEIDE_ROOT) { $env:CUBEIDE_ROOT } else { 'C:\ST\STM32CubeIDE_1.11.0\STM32CubeIDE' })
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$proj = Join-Path $repo 'ModbusMasterWithEthernet'
$src  = Join-Path $repo 'bootloader'
$out  = Join-Path $src 'build'
New-Item -ItemType Directory -Force $out | Out-Null

$gcc = Get-ChildItem (Join-Path $CubeIdeRoot 'plugins') -Directory -Filter 'com.st.stm32cube.ide.mcu.externaltools.gnu-tools-for-stm32.*' |
       Sort-Object Name -Descending | ForEach-Object { Join-Path $_.FullName 'tools\bin' } |
       Where-Object { Test-Path (Join-Path $_ 'arm-none-eabi-gcc.exe') } | Select-Object -First 1
if (-not $gcc) { throw "arm-none-eabi-gcc not found under $CubeIdeRoot\plugins (set CUBEIDE_ROOT)" }
$env:PATH = "$gcc;$env:PATH"

$elf = Join-Path $out 'boot.elf'
$args = @(
    '-mcpu=cortex-m4', '-mthumb', '-mfloat-abi=soft', '-Os', '-g',
    '-std=gnu11', '-Wall', '-Wextra', '-Werror',
    '-ffreestanding', '-ffunction-sections', '-fdata-sections', '-fno-common',
    '-DSTM32F303xC',
    "-I$proj\Core\Inc", "-I$proj\Drivers\CMSIS\Device\ST\STM32F3xx\Include", "-I$proj\Drivers\CMSIS\Include",
    (Join-Path $src 'boot.c'), (Join-Path $proj 'Core\Src\fw_image.c'),
    '-nostdlib', '-nostartfiles', "-T$(Join-Path $src 'boot.ld')", '-Wl,--gc-sections',
    "-Wl,-Map=$(Join-Path $out 'boot.map')", '-lgcc', '-o', $elf
)
& arm-none-eabi-gcc @args
if ($LASTEXITCODE -ne 0) { throw "bootloader build failed" }
& arm-none-eabi-objcopy -O binary $elf (Join-Path $out 'boot.bin')
$size = (Get-Item (Join-Path $out 'boot.bin')).Length
Write-Host ("BOOTLOADER OK: {0:N0} B of 4096 B ({1:P0})" -f $size, ($size / 4096))
if ($size -gt 4096) { throw "bootloader is over 4 KB" }
