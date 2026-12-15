<#
.SYNOPSIS
  Run host-side unit tests (tests/host) with gcc + AddressSanitizer in WSL.
.EXAMPLE
  .\tools\test.ps1          # build changed tests and run all
  .\tools\test.ps1 -Clean   # rebuild everything
#>
[CmdletBinding()]
param([switch]$Clean)

$ErrorActionPreference = 'Stop'
$hostDir = Join-Path (Split-Path -Parent $PSScriptRoot) 'tests\host'
if (-not (Get-Command wsl -ErrorAction SilentlyContinue)) { throw 'WSL not found: the host tests need gcc (WSL Ubuntu).' }

$linuxDir = (& wsl -e wslpath -a ($hostDir -replace '\\', '/')).Trim()
$target = if ($Clean) { 'clean run' } else { 'run' }
& wsl -e sh -c "cd '$linuxDir' && make --no-print-directory $target"
exit $LASTEXITCODE
