<#
.SYNOPSIS
Runs the local dashboard-controlled L_Gangtok world on Windows.
.DESCRIPTION
Flight reduces lighting, shadows and viewport resolution for integrated GPUs.
Balanced keeps more lighting detail. Project uses your usual video settings.
Training runs a standalone null-RHI simulation that saves no sensor data or camera frames.
The other profiles save sensor data in Saved/DarjeelingLab. All of them publish their mission bridge.
To train, prefer scripts/train.ps1, which starts its own simulation over a much faster link.
#>
[CmdletBinding()]
param(
    [string]$Engine = "$env:ProgramFiles\Epic Games\UE_5.8",
    [ValidateSet('Flight','Balanced','Project','Training')][string]$Profile = 'Flight',
    [switch]$InEditor,
    [switch]$Offscreen,
    [switch]$NoCameraFrames,
    [ValidateRange(0, 10000)][int]$ProfileFrames = 0
)
$ErrorActionPreference = 'Stop'
$project = (Resolve-Path (Join-Path $PSScriptRoot '../unreal/AeroSentineal 5.8 - 5/AeroSentineal.uproject')).Path
$projectDirectory = Split-Path $project
if ($InEditor -and ($Offscreen -or $ProfileFrames)) {
    throw 'Offscreen and ProfileFrames require a standalone game.'
}
if ($Profile -eq 'Training' -and $InEditor) {
    throw 'Training is a standalone profile; do not combine it with -InEditor.'
}
$executable = if ($InEditor) { 'UnrealEditor.exe' } else { 'UnrealEditor-Cmd.exe' }
$editor = Join-Path $Engine "Engine/Binaries/Win64/$executable"
if (!(Test-Path -LiteralPath $editor)) { throw "Could not find $editor. Supply -Engine with your UE 5.8 installation." }
$options = @($project, '/Game/AeroSentinel/World/Levels/L_Gangtok', '-NoLiveCoding')
if (!$InEditor) { $options += '-game','-windowed','-ResX=1280','-ResY=720' }
$commands = @()
if ($Profile -eq 'Flight') {
    $commands += 'sg.GlobalIlluminationQuality 0','sg.ReflectionQuality 0','sg.ShadowQuality 1',
        'sg.PostProcessQuality 1','sg.EffectsQuality 1','sg.FoliageQuality 1',
        'r.RayTracing.Enable 0','r.Shadow.Virtual.SMRT.RayCountDirectional 1',
        'r.VolumetricCloud 0','r.ScreenPercentage 65','t.MaxFPS 30'
    if ($InEditor) {
        $commands += 'r.Editor.Viewport.OverridePIEScreenPercentage 0'
        $options += '-ini:EditorSettings:[/Script/UnrealEd.EditorPerformanceSettings]:bThrottleCPUWhenNotForeground=False'
    }
} elseif ($Profile -eq 'Balanced') {
    $commands += 'sg.GlobalIlluminationQuality 1','sg.ReflectionQuality 1','sg.ShadowQuality 1','r.ScreenPercentage 75'
    if ($InEditor) { $commands += 'r.Editor.Viewport.OverridePIEScreenPercentage 0' }
} elseif ($Profile -eq 'Training') {
    $commands += 'sg.GlobalIlluminationQuality 0','sg.ReflectionQuality 0','sg.ShadowQuality 0',
        'sg.PostProcessQuality 0','sg.EffectsQuality 0','sg.FoliageQuality 0',
        'r.RayTracing.Enable 0','r.VolumetricCloud 0','t.MaxFPS 0','aero.CameraFrames 0'
    $options += '-NoVSync','-AeroNoRecords'
    if (!$Offscreen) { $options += '-nullrhi' }
}
if (!$InEditor) { $commands += 't.IdleWhenNotForeground 0' }
if ($NoCameraFrames -and $Profile -ne 'Training') { $commands += 'aero.CameraFrames 0' }
if ($ProfileFrames) {
    # Hold the dock view and weather while comparing profiles on the same GPU.
    $profileDirectory = Join-Path $projectDirectory "Saved/GraphicsProfile/$Profile"
    New-Item -ItemType Directory -Path $profileDirectory -Force | Out-Null
    $commands += 'aero.Weather clear','slomo 0.001','t.MaxFPS 0'
    $options += "-csvCaptureFrames=$ProfileFrames",'-csvCompression=0','-csvGpuStats','-NoVSync','-ExitAfterCsvProfiling'
    $options += "-UserDir=$profileDirectory/","-abslog=$profileDirectory/Unreal.log"
    $bridgeDirectory = Join-Path $profileDirectory 'Bridge'
    $datasetRoot = "Saved/GraphicsProfile/$Profile/Captures"
} else {
    $datasetRoot = 'Saved/DarjeelingLab'
    $bridgeDirectory = if ($env:AEROSENTINEL_UNREAL_BRIDGE_DIR) {
        $env:AEROSENTINEL_UNREAL_BRIDGE_DIR
    } else {
        Join-Path $projectDirectory 'Simulation/AgentBridge'
    }
    Write-Host "Unreal profile: $Profile"
    Write-Host "Sensor data: $(Join-Path $projectDirectory $datasetRoot)"
    Write-Host "Dashboard mission bridge: $bridgeDirectory"
}
$options += "-AeroBridgeDir=$bridgeDirectory"
$options += "-ini:Game:[/Script/AeroSentineal.AeroSimSettings]:DatasetRootDirectory=$datasetRoot"
if ($commands) { $options += "-ExecCmds=$($commands -join ',')" }
if ($Offscreen) { $options += @('-RenderOffscreen', '-nosound', '-unattended') }
& $editor @options
exit $LASTEXITCODE
