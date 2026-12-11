<#
.SYNOPSIS
  Hardware-in-the-loop tests (ST-LINK + debug UART + switch mirror port).
.EXAMPLE
  tools\hil.ps1 detect
  tools\hil.ps1 run boot resets:10 watchdog
  tools\hil.ps1 run --no-flash soak:30
  tools\hil.ps1 analyze dump7.pcapng -v
.NOTES
  Uses its own virtual environment in tools\hil\.venv so that none of the other
  Python installations on this machine are touched. Created on first use.
#>
$ErrorActionPreference = 'Stop'
$hil  = Join-Path $PSScriptRoot 'hil'
$venv = Join-Path $hil '.venv'
$vpy  = Join-Path $venv 'Scripts\python.exe'
if (-not (Test-Path $vpy)) {
    $base = (& py -3 -c "import sys; print(sys.executable)").Trim()
    Write-Host "Creating $venv from $base"
    & $base -m venv $venv
    & $vpy -m pip install --disable-pip-version-check -q -r (Join-Path $hil 'requirements.txt')
}
& $vpy (Join-Path $hil 'hil.py') @args
exit $LASTEXITCODE
