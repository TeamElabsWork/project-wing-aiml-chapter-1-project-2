# AeroSentinel

**Simulation-first autonomous monitoring for disaster-prone regions.**

AeroSentinel combines a 2D geospatial simulator, an Unreal Engine 5 environment, Python services, and an operator dashboard. It records patrol observations, analyzes measurements over time, supports targeted investigation, and presents results for review.

> **ELabs proprietary software.** This project is not open source. All rights are reserved; see [LICENSE](LICENSE).
>
> **Development status:** simulation and demonstration software only. It is not certified for emergency response, autonomous real-world flight, or operational risk decisions.

## System architecture

```mermaid
flowchart LR
    subgraph Sources["Simulation sources"]
        UE["Unreal Engine 5<br/>World, hazards, virtual sensors"]
        GeoSim["Python geo-simulator<br/>FloodWorld and MockDrone"]
    end

    subgraph Services["Python services"]
        Watcher["Unreal sensor-record watcher"]
        API["FastAPI<br/>Monitoring and experiment APIs"]
        Ingest["Validation and ingestion"]
        Mission["Mission runtime<br/>Scheduler, planner, investigation"]
        Bridge["Session-scoped Unreal bridge"]
        Intel["Detection, trends, risk, alerts"]
    end

    subgraph Storage["Persistence"]
        Regional[("Regional repository<br/>SQLite by default")]
        Journal[("Experiment journal<br/>SQLite")]
        Media[("Image store<br/>Local; MinIO supported")]
    end

    Dashboard["React operator dashboard"]

    UE -->|"Sensor export files"| Watcher
    Watcher -->|"Validated REST requests"| API
    GeoSim -->|"Simulated observations"| Ingest
    API --> Ingest
    API --> Mission
    Mission <-->|"Sequenced actions and receipts"| Bridge
    Bridge <-->|"Local session bridge"| UE
    Ingest --> Regional
    Ingest --> Intel
    Intel --> Regional
    API <-->|"Queries and operator commands"| Dashboard
    API <-->|"Runs, events, and replay records"| Journal
    API <-->|"Uploaded and replay media"| Media
```

The Unreal sensor watcher and the mission bridge are separate paths: the watcher forwards exported sensor records to the monitoring API; the bridge exchanges session-scoped control actions and receipts for kinematic Unreal missions. The numerical Python simulator can run without Unreal.

## Patrol workflow

```mermaid
flowchart TD
    Start["Scheduled patrol or operator request"] --> Ready{"Docked and battery ready?"}
    Ready -- No --> Wait["Wait for charging"]
    Wait --> Start
    Ready -- Yes --> Plan["Load or generate patrol route"]
    Plan --> Patrol["Fly route and capture sensor data"]
    Patrol --> Store["Validate and store observations"]
    Store --> Analyze["Run detection, trend, and risk analysis"]
    Analyze --> Candidate{"Investigation needed?"}
    Candidate -- Yes --> Investigate["Approach, recapture, and verify"]
    Investigate --> Verified{"Actionable event?"}
    Verified -- Yes --> Alert["Create or escalate alert"]
    Verified -- No --> Continue["Continue patrol"]
    Candidate -- No --> Continue
    Alert --> Publish["Publish status, evidence, and alerts"]
    Continue --> Publish
    Publish --> ReturnCheck{"Route complete or battery reserve reached?"}
    ReturnCheck -- No --> Patrol
    ReturnCheck -- Yes --> Dock["Return, dock, and recharge"]
    Dock --> Start
```

## Implemented software scope

| Area | Current scope |
|---|---|
| Contracts and storage | Versioned Pydantic contracts, SQLite local storage, and PostgreSQL/PostGIS/Timescale and MinIO integration paths |
| Ingestion and API | Validated REST ingestion, Unreal record watcher, SQLite dead-letter quarantine/retry, optional API-key protection, and WebSocket alerts |
| Simulation and autonomy | Seeded Python flood/fire simulation; Unreal valley and virtual sensors; battery-aware patrol/investigation scheduling; multi-region coordination; optional wind/no-fly/risk planning |
| Perception and intelligence | Scalar and optional image detection, calibrated flood/fire segmentation, anomaly/trend analysis, baseline risk scoring, alert escalation, and JSONL/webhook notifications |
| Dashboard | React operator interface for maps, scenarios, missions, incidents, replay, experiments, and live alerts |
| Unreal PPO | PyTorch PPO trainer with checkpoint save/load, held-out evaluation, and a same-seed random-action baseline |
| Validation | Python tests, dashboard build/tests, and CI checks; automated Unreal build and interactive runtime checks are not configured |

This table describes implemented code, not end-to-end runtime sign-off. Unreal terrain and hazard models are simulations, and synthetic model metrics do not establish performance on real imagery or sensor data.

## Run locally on Windows

Run commands from the repository root in PowerShell. The dashboard package is in `dashboard`; running `npm run dev` from the repository root will not work.

### 1. Install dependencies

Python 3.11 or newer and Node.js 22 are used by the project workflows.

```powershell
py -3.11 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -e .\packages\schemas -e ".\python[dev]"
npm.cmd ci --prefix dashboard
```

### 2. Start the API and dashboard

Use two PowerShell terminals, both at the repository root.

**Terminal A - API and local SQLite stores**

```powershell
& .\scripts\start_local_api.ps1
```

**Terminal B - dashboard**

```powershell
npm.cmd --prefix dashboard run dev -- --host 127.0.0.1 --strictPort
```

Open the [AeroSentinel dashboard](http://127.0.0.1:5173). The API health check is at [http://127.0.0.1:8000/health](http://127.0.0.1:8000/health), and the interactive API reference is at [http://127.0.0.1:8000/docs](http://127.0.0.1:8000/docs). The dashboard can start with empty observations; connect a simulator or sensor feed to populate regional data.

### 3. Run the numerical demo

In another terminal:

```powershell
.\.venv\Scripts\python.exe .\scripts\run_demo.py
```

The demo exercises the local simulated patrol and observation pipeline without Unreal or a physical drone.

### Optional: run the Unreal environment

The checked-in UE project is `unreal/AeroSentineal 5.8 - 5/AeroSentineal.uproject`. With Unreal Engine 5.8 installed at the default path, build the editor target from the repository root:

```powershell
$project = (Resolve-Path '.\unreal\AeroSentineal 5.8 - 5\AeroSentineal.uproject').Path
$ue = 'C:\Program Files\Epic Games\UE_5.8'
& "$ue\Engine\Build\BatchFiles\Build.bat" AeroSentinealEditor Win64 Development "-Project=$project" -WaitMutex
```

Then launch the valley in the editor:

```powershell
& .\scripts\start_valley.ps1 -Profile Flight -InEditor
```

For dashboard-controlled Unreal missions, keep the API and dashboard running, start the Unreal world, and submit an Unreal mission from the dashboard. For the telemetry-only path, run `scripts/ingest_unreal_records.py` against the Unreal sensor export directory.

### Forward Unreal sensor records

The launcher writes live records to `unreal/AeroSentineal 5.8 - 5/Saved/DarjeelingLab`. With the API running, start the watcher from the repository root in another PowerShell terminal:

```powershell
$dataRoot = $env:UNREAL_DATASET_ROOT
if (-not $dataRoot) { $dataRoot = 'unreal\AeroSentineal 5.8 - 5\Saved\DarjeelingLab' }
$regionId = $env:UNREAL_REGION_ID
if (-not $regionId) { $regionId = 'darjeeling-live' }
.\.venv\Scripts\python.exe .\scripts\ingest_unreal_records.py `
  --data $dataRoot --region-id $regionId --watch
```

If GNU Make is installed, the equivalent target is `make ingest-unreal`. Both methods default to region `darjeeling-live`; set `UNREAL_DATASET_ROOT` or `UNREAL_REGION_ID` in the environment to use a different export directory or region. This watcher only ingests records; it does not control the drone. The separate `Simulation/Datasets` tree is used for model-training exports.

## Verify changes

```powershell
.\.venv\Scripts\ruff.exe check packages python integration scripts
.\.venv\Scripts\python.exe -m pytest packages\schemas\tests python\tests integration\tests -q
npm.cmd --prefix dashboard run build
node --experimental-strip-types --test dashboard/tests/*.test.mjs
```

The automated CI checks Python and dashboard code. Unreal Engine builds and interactive simulation runs are not currently part of that CI workflow.

## What remains before Unreal RL training

**The PPO trainer is written; a long training run is not the next step yet.** The Unreal bridge and training loop need a controlled runtime check first. The latest Unreal attempts in this environment did not complete: an Editor DLL lock prevented linking, the standalone target reported `bIsSpatiallyLoaded` compile errors in `AeroDockingStation.cpp` and `AeroDronePawn.cpp`, and a rendered launch ran out of virtual memory.

Work through these gates in order:

1. **Get a clean Unreal 5.8 build and launch.** Resolve the compile errors, close any Editor process holding the module DLL, and open `L_AeroValley` in PIE. Use a rendered run when checking camera output; a headless or `-nullrhi` run cannot validate image capture.
2. **Verify the complete RL transition.** Confirm reset, action submission, simulation advancement, reward calculation, and the next observation all refer to the same session and step. Check that the drone moves and that observations contain the expected 14 policy values.
3. **Verify fresh sensor data end to end.** Confirm RGB and thermal files are created and their references resolve; ingest fresh Unreal records and check the API, WebSocket proxy, and dashboard. Seismic contract and API support are implemented; confirm fresh Unreal Seismic records appear in the live data path as well.
4. **Run only a short PPO smoke test.** With PIE and the bridge working, train to an isolated `runs/` output directory, reload the `.pt` checkpoint, then compare its held-out evaluation with the same-seed random baseline. Review the metrics before increasing the timestep or episode counts.
5. **Validate deployment integrations separately.** PostgreSQL/PostGIS and MinIO service-level checks remain outstanding. They are not prerequisites for a local SQLite-based Unreal PPO smoke test.

Install the optional RL dependencies from the repository root:

```powershell
.\.venv\Scripts\python.exe -m pip install -e .\packages\schemas -e ".\python[rl]"
```

After gates 1–3 pass, the documented short-run command and full evaluation procedure are in [docs/ml-training.md](docs/ml-training.md). Training has **not** been run from this repository state. Physical hardware, real-flight validation, and ROS 2/PX4 integration are outside this simulation-only milestone.

## Repository map

| Path | Purpose |
|---|---|
| `packages/schemas/` | Shared data contracts and `DroneInterface` |
| `python/src/aerosentinel/api/` | FastAPI endpoints |
| `python/src/aerosentinel/ingestion/` | Observation validation and ingestion |
| `python/src/aerosentinel/storage/` | Regional repositories and image storage |
| `python/src/aerosentinel/autonomy/` | Mock/Unreal adapters, scheduling, planning, and investigation |
| `python/src/aerosentinel/perception/` | Detection and measurement |
| `python/src/aerosentinel/intelligence/` | Trend, anomaly, risk, and alert processing |
| `unreal/AeroSentineal 5.8 - 5/` | Unreal Engine simulation project |
| `dashboard/` | React operator interface |
| `integration/` | End-to-end tests |

## Current limitations

- The project has no validated real-drone or hardware integration. ROS 2/PX4 and field deployment remain future work.
- Risk and detection models require evaluation on representative, labeled data. Synthetic-only model results are not deployable performance claims.
- The local workflow uses SQLite. PostgreSQL/PostGIS/Timescale and MinIO paths need deployment validation.
- The latest Unreal build/render checks did not complete; resolve the listed build/runtime blockers before starting PPO training.
- A trained Unreal policy, checkpoint reload against a live Unreal session, and rendered RGB/thermal capture have not been validated.
- The dashboard requires the API for live data, and sensor observations must be supplied by a simulator or ingestion feed.

## Ownership

AeroSentinel, its original source code, project documentation, and ELabs-created assets are proprietary to ELabs. Access to this repository does not grant permission to use, copy, modify, distribute, or sublicense its contents. Third-party components and assets remain subject to their own license terms.

See [LICENSE](LICENSE) for the repository's proprietary terms.
