# Launches the Ditto web bridge from the project local virtual environment.
# Intended to be called by a Task Scheduler task at logon, running as the user and NOT elevated.
# The Ditto side may run elevated. This side must not.

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$python = Join-Path $root "dwvenv\Scripts\python.exe"
$entry = Join-Path $root "app.py"

if (-not (Test-Path $python)) {
    throw "Virtual environment python not found at $python"
}

if (-not (Test-Path $entry)) {
    throw "app.py not found at $entry"
}

& $python $entry
