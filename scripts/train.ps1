<#
.SYNOPSIS
Trains the AeroSentinel models in the Unreal simulation.
.DESCRIPTION
Starts and stops its own simulation; the Unreal Editor does not need to be open.

  .\scripts\train.ps1 fly                 train the flight policy (add -Resume to continue a stopped run)
  .\scripts\train.ps1 test                fly the trained policy on scenarios it has not seen
  .\scripts\train.ps1 patrol              train the agent that finds and reports disasters by itself
  .\scripts\train.ps1 patrol-test         examine it in the simulation, in worlds it has not seen
  .\scripts\train.ps1 data                record sensor data for the risk models
  .\scripts\train.ps1 data -Images        also record labelled camera frames for the detector
  .\scripts\train.ps1 data -Drones 3      several drones record each world together, from different regions
  .\scripts\train.ps1 risk                train the LSTM and XGBoost risk models on the recorded data
  .\scripts\train.ps1 detect              train the YOLO detector on the recorded frames (-Resume continues it)

Ctrl+C stops safely. Results are kept in runs/.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)][ValidateSet('fly', 'test', 'patrol', 'patrol-test', 'data', 'risk', 'detect')][string]$Task,
    [ValidatePattern('^[A-Za-z0-9_-]+$')][string]$Name = 'main',
    [ValidatePattern('^[A-Za-z0-9_-]+$')][string]$DataName = $Name,
    [ValidateRange(1, 1000000000)][int]$Steps = 1000000,
    [switch]$Resume,
    [ValidateRange(1, 1000)][int]$Episodes = 50,
    [ValidateRange(1, 1000)][int]$Runs = 20,
    [ValidateRange(0, 1000000)][int]$FirstSeed = 1,
    [switch]$Images,
    [ValidateRange(1, 5)][int]$Drones = 1,
    [ValidateRange(1, 1000)][int]$Epochs = 30,
    [string]$Engine
)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$python = Join-Path $root '.venv\Scripts\python.exe'
if (!(Test-Path -LiteralPath $python)) { throw "The Python environment is missing: $python. See docs/ml-training.md." }
$flight = Join-Path $root "runs\flight\$Name"
# Sensor-only and camera datasets are kept apart, so that either can be added to later.
$sensorData = Join-Path $root "runs\data\$DataName-sensors"
$imageData = Join-Path $root "runs\data\$DataName-images"
$engineOption = if ($Engine) { @('--engine', $Engine) } else { @() }

function Invoke-Training([string[]]$Options) {
    & $python -u @Options
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}
function Assert-Package([string]$Package) {
    & $python -c "import importlib.util, sys; sys.exit(importlib.util.find_spec('$Package') is None)"
    if ($LASTEXITCODE) { throw "The Python package '$Package' is not installed. See 'Set up' in docs/ml-training.md." }
}

Push-Location $root
try {
    switch ($Task) {
        'fly' {
            $options = @('-m', 'aerosentinel.autonomy.train_unreal_rl', 'train', '--launch', '--output', $flight,
                '--timesteps', $Steps, '--eval-episodes', $Episodes) + $engineOption
            if ($Resume) { $options += '--resume' }
            Invoke-Training $options
        }
        'test' {
            $model = "$flight-best.pt"
            if (!(Test-Path -LiteralPath $model)) { $model = "$flight.pt" }
            if (!(Test-Path -LiteralPath $model)) { throw "No trained policy called '$Name' yet. Run: .\scripts\train.ps1 fly -Name $Name" }
            # Seeds away from the 10000 range that ends every training run.
            Invoke-Training (@('-m', 'aerosentinel.autonomy.train_unreal_rl', 'evaluate', $model, '--launch',
                '--episodes', $Episodes, '--seed', 500000) + $engineOption)
        }
        'patrol' {
            $options = @('-m', 'aerosentinel.autonomy.train_patrol', 'train', '--output', (Join-Path $root "runs\patrol\$Name")) + $engineOption
            if ($PSBoundParameters.ContainsKey('Steps')) { $options += @('--decisions', $Steps) }
            Invoke-Training $options
        }
        'patrol-test' {
            $agent = Join-Path $root "runs\patrol\$Name.pt"
            if (!(Test-Path -LiteralPath $agent)) { throw "No patrol agent called '$Name' yet. Run: .\scripts\train.ps1 patrol -Name $Name" }
            $pilot = @("$flight-best.pt", "$flight.pt", (Join-Path $root 'runs\flight\a-best.pt')) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
            if (!$pilot) { throw 'The agent needs a trained flight policy to fly the drone. Run: .\scripts\train.ps1 fly' }
            Invoke-Training (@('-m', 'aerosentinel.autonomy.train_patrol', 'evaluate', $agent, '--flight', $pilot,
                '--episodes', [Math]::Min($Episodes, 200)) + $engineOption)
        }
        'data' {
            $output = if ($Images) { $imageData } else { $sensorData }
            $options = @('-m', 'aerosentinel.datagen.unreal_collect', '--output', $output, '--runs', $Runs,
                '--first-seed', $FirstSeed, '--drones', $Drones) + $engineOption
            if ($Images) { $options += '--images' }
            Invoke-Training $options
        }
        'risk' {
            if (!(Test-Path -LiteralPath $sensorData)) { throw 'No sensor data yet. Run: .\scripts\train.ps1 data' }
            foreach ($model in 'lstm', 'xgboost') {
                if ($model -eq 'xgboost') { Assert-Package 'xgboost' }
                $extension = if ($model -eq 'lstm') { 'pt' } else { 'json' }
                Invoke-Training @('-m', 'aerosentinel.intelligence.train_risk', '--model', $model, '--data', $sensorData,
                    '--horizon-seconds', 300, '--epochs', $Epochs, '--output', (Join-Path $root "runs\risk\$Name-$model.$extension"))
            }
        }
        'detect' {
            Assert-Package 'ultralytics'
            $dataset = Join-Path $root "runs\data\$DataName-yolo"
            $pictures = Join-Path $dataset 'dataset.yaml'
            $options = @('-m', 'aerosentinel.perception.train_yolo', '--data', $pictures, '--epochs', $Epochs,
                '--output', (Join-Path $root "runs\detection\$Name"))
            if ($Resume) {
                $options += '--resume'
            } elseif (Test-Path -LiteralPath (Join-Path $root "runs\detection\$Name\weights\last.pt")) {
                throw "The detector '$Name' exists. Add -Resume to continue it, or train another: -Name other -DataName $DataName"
            } elseif (Test-Path -LiteralPath $imageData) {
                Invoke-Training @('scripts\build_unreal_yolo_dataset.py', $imageData, $dataset, '--train-empty-share', '0.25')
            } elseif (!(Test-Path -LiteralPath $pictures)) {
                throw 'No camera data yet. Run: .\scripts\train.ps1 data -Images'
            } # otherwise the picture set was prepared by hand, for example from several recordings
            Invoke-Training $options
        }
    }
} finally {
    Pop-Location
}
