# SPDX-License-Identifier: GPL-3.0-or-later
# Runs tools/test/testrun.py with the repository's Python (tools\.venv when it exists, else py -3 / python), passing every argument on.
#
#   pwsh -File tools\test\run_suite.ps1 run smoke
#   pwsh -File tools\test\run_suite.ps1 ab --b "NXRT_GFX_ASYNC_COMPUTE=true" --names off,on
#   pwsh -File tools\test\run_suite.ps1 queue run
#
# docs/TESTING.md has the rest. Exit code: testrun.py's (0 passed, 1 something failed, 2 could not start).
$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$venv = Join-Path $root "tools\.venv\Scripts\python.exe"
if (Test-Path $venv) { $py = @($venv) }
elseif (Get-Command py -ErrorAction SilentlyContinue) { $py = @("py", "-3") }
elseif (Get-Command python -ErrorAction SilentlyContinue) { $py = @("python") }
else { throw "no Python found: run Set up first (it makes tools\.venv), or install Python 3.9+" }
$exe = $py[0]
$pre = @()
if ($py.Count -gt 1) { $pre = $py[1..($py.Count - 1)] }
& $exe @pre -I (Join-Path $PSScriptRoot "testrun.py") @args
exit $LASTEXITCODE
