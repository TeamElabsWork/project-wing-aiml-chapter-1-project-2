# AeroSentinel C4 and C5 handover

Team baseline: `TeamElabsWork/project-wing-aiml-chapter-1-project-2`, commit `0acab543bac4b7dba0b70b6d41f9943a6b6d7e91`.

C4 plans a back-and-forth coverage route and estimates duration and battery use. C5 approaches a simulated anomaly, captures readings at four observation positions, and runs a verification callback with battery-reserve checks. The team already implemented these modules.

## 1. Run the Python demo

Open your team checkout in VS Code. Copy `demo_c4_c5.py` into the checkout's top-level folder (beside `README.md`). Open a PowerShell terminal there. If you already have the team's working `.venv`, use the last command directly:

```powershell
py -3.11 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -e .\packages\schemas -e .\python
.\.venv\Scripts\python.exe .\demo_c4_c5.py
```

The included `python-evidence.json` records the actual result on the pinned team source. The demo callback confirms four water-level samples. It is a synthetic test rule, and its confidence value is set by the demo.

## 2. Show the team simulation in Unreal and Aura

The team's launcher expects `unreal/AeroSentineal/`, while the pinned checkout stores its project inside `unreal/AeroSentineal 5.8 - 5/`. Copy `unreal-project-path.patch` to the top-level checkout and run:

```powershell
git apply --check .\unreal-project-path.patch
git apply .\unreal-project-path.patch
& .\scripts\start_valley.ps1 -Profile Flight -InEditor
```

If Unreal needs to compile the module, use the team README's Windows build command with the actual `.uproject` path. If you already have the project open, locate `L_AeroValley` in the Content Browser and open it. Use the team's existing project, not the blank MyProject starter.

1. Open **Edit → Plugins**, enable Aura for this project if needed, and restart. Click **Aura** at the top and check that it connects.
2. In Aura, ask: “Inspect the active L_AeroValley level. Show me which actor starts the patrol and which existing console command queues a landslide investigation. Explain what I should watch in Play mode. Inspect only.”
3. Click **Play → Selected Viewport** and observe the docked drone start its patrol.
4. Click the viewport, open the Unreal console with the backtick key, and enter `aero.Anomaly landslide zone`. The team simulation loads the Hilly zone if needed and queues an investigation. Enter `aero.Anomaly status` to inspect the simulated event. Capture the viewport and Output Log for your submission.

## 3. Optional native Unreal verification report

Use this for a scripted bridge check. Launch both Unreal and the API with the same bridge directory. Run the following in each fresh PowerShell tab, starting from the checkout root:

```powershell
$env:AEROSENTINEL_UNREAL_BRIDGE_DIR = Join-Path (Get-Location).Path 'unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge'
```

If your checkout uses the other project directory, adjust the path to match your project. In tab 1, run the patched launcher from step 2 and press Play. In tab 2, start the API and wait for its startup message:

```powershell
& .\scripts\start_local_api.ps1
```

In tab 3, run the team's native verifier:

```powershell
.\.venv\Scripts\python.exe .\scripts\verify_unreal_mission.py --output .\unreal-mission-evidence.json
```

This verifier exercises Unreal flight, investigation commands, replay, and docking. The Python demo separately exercises the C4/C5 Python functions. Only submit a native report if that command succeeds on your PC.

## What you can report now

“The C4 and C5 demo ran against the team’s modules using synthetic observations. C4 generated 48 waypoints and estimated 16.71% battery use. C5 returned eight evidence observations and reset its controller to patrol. I have the team Unreal scene and a native verification procedure for the live demonstration.”

Unreal Editor and Aura were unavailable in the build workspace. The included evidence covers the Python run. The live editor and bridge need verification on the Windows PC.
