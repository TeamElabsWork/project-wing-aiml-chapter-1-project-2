# Starts the local dashboard API with the Darjeeling sensor store and mission journal.
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$python = Join-Path $root '.venv\Scripts\python.exe'
if (!(Test-Path -LiteralPath $python)) {
    throw 'Create the repository .venv and install the Python packages first.'
}

if ([string]::IsNullOrWhiteSpace($env:AEROSENTINEL_UNREAL_BRIDGE_DIR)) {
    $env:AEROSENTINEL_UNREAL_BRIDGE_DIR = Join-Path $root 'unreal\AeroSentineal 5.8 - 5\Simulation\AgentBridge'
}

$data = Join-Path $root 'data'
New-Item -ItemType Directory -Path $data -Force | Out-Null
Remove-Item Env:DATABASE_URL, Env:OBJECT_STORE_URL -ErrorAction SilentlyContinue
$env:AEROSENTINEL_DB_PATH = Join-Path $data 'darjeeling-lab.sqlite3'
$env:AEROSENTINEL_EXPERIMENT_DB_PATH = Join-Path $data 'aerosentinel-missions.sqlite3'
$env:AEROSENTINEL_MEDIA_DIR = Join-Path $data 'mission-media'

Write-Host "Regional sensor database: $env:AEROSENTINEL_DB_PATH"
Write-Host "Scenario and mission journal: $env:AEROSENTINEL_EXPERIMENT_DB_PATH"
& $python -m uvicorn aerosentinel.api.app:app --host 127.0.0.1 --port 8000
exit $LASTEXITCODE
