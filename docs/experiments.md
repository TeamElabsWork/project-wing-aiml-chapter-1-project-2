# AeroSentinel experiment platform

## Windows quick start

Open PowerShell at the repository root. Install the local requirements once.

```powershell
py -3.11 -m venv .venv
.\.venv\Scripts\python.exe -m pip install -e .\packages\schemas -e ".\python[dev]"
npm.cmd --prefix dashboard ci
```

Start the API in one tab. Both the Darjeeling sensor feed and the experiment workspace use this API. The launcher opens the regional sensor database and the saved scenario journal together.

```powershell
& .\scripts\start_local_api.ps1
```

Start Vite in another tab.

```powershell
npm.cmd --prefix dashboard run dev -- --host 127.0.0.1 --strictPort --config vite.config.ts
```

Open the [dashboard](http://127.0.0.1:5173). Load and save **River Flood A** in Scenario Studio.
Choose **Configure mission**. In **Route editor**, click inside the blue boundary to add waypoints
in flight order. The route and estimated battery update as you edit. With no waypoints, the
planner generates a coverage route. **Start mission** submits the previewed waypoints, and
**Mission control and telemetry** shows the submitted route. Your draft stays available while
you switch dashboard workspaces. The running mission also shows the source, simulated time,
AGL altitude, latest readings' health, and command
outcomes. The four authoring starters cover flood, fire, dropout and combined hazards. The fifth
starter is reserved for evaluation. For stationary measurements near the flood centre, use one
waypoint at the flood coordinates. The default coverage plan repeatedly patrols until time or
battery limits require a return.

Select the same run in Incidents or Replay. Replay reads a captured snapshot and has no control
path. In Experiments, select a saved held-out scenario, compare fixed and adaptive strategies, or
open a run's HTML/JSON report. An OpenStreetMap backdrop uses the network. Local zone outlines,
markers and routes render independently of tile availability.

### Fly a saved scenario in L_AeroValley

1. Build the tracked `AeroSentinealEditor` target for your installed UE 5.8. Start the API and Vite with the commands above.
2. In another PowerShell tab run `& .\scripts\start_valley.ps1`. This opens a standalone L_AeroValley game with the local mission bridge and the Flight graphics profile. You can also use `-InEditor` to open the map with the same settings, then press **Play**. Use one world per bridge directory. The launcher accepts `-Offscreen` for a camera-enabled background run and `-Profile Project` for your usual Unreal rendering settings.
3. In Scenario Studio, use the L_AeroValley starter, or centre a draft around the connected dock and then save it. In Missions, select the saved revision and **Unreal**. Check the reported dock, limits and route preview. Native waypoint altitude is metres above the dock. Use the fixed strategy for Unreal.
4. Start the mission. The API records the pending command, dispatches it and records the matching Unreal receipt. Request an investigation, resume patrol or return to the dock from Missions. Stop commands return the drone to the dock and mark the run cancelled on release. If the world disconnects, consult the last acknowledgement, heartbeat and telemetry age.
5. Use **Open recorded flight** in Missions, or select the run in Replay. Scrub to inspect native pose, measured readings, health, command transitions and published RGB/false-colour frames. **Link to this moment** bookmarks the selected time. Replay reads SQLite and the media store and also works with Unreal closed. Keep both the journal database and its media directory when moving recordings to another installation. Live launcher sessions save raw Unreal captures under `unreal/AeroSentineal 5.8 - 5/Saved/DarjeelingLab`. The Unreal heartbeat tells the mission API where to read each run's files.

To exercise the same API against a running world and verify both image streams, run
`.\.venv\Scripts\python.exe .\scripts\verify_unreal_mission.py --require-frames`.
The check saves a new scenario, executes a short flight and records its own run.
To check the connection before flying, open [mission capabilities](http://127.0.0.1:5173/api/experiments/capabilities)
and look for `unreal.state` set to `ready`. If you want autonomous Play in Editor readings in
**Overview**, run the [sensor watcher](../README.md#forward-unreal-sensor-records)
against the same `DarjeelingLab` directory. Dashboard-controlled missions populate **Missions**
and **Replay** through their native recorder.
To run a second independent world and API, set `AEROSENTINEL_UNREAL_BRIDGE_DIR` to the same
absolute directory in both shells. The launcher passes it to Unreal through `-AeroBridgeDir=`.

The world publishes its level, dock, capabilities and ownership every 0.75 wall seconds. A
heartbeat ages out after five seconds. Each managed flight step uses the recent frame duration
(clamped to 50–250 ms of wall time), scaled by the requested speed, up to 0.5 simulated seconds.
The native integrator splits the advance into slices of up to 50 ms. A receipt must match the world instance, session, run, step and
command before the dashboard can show **Applied**. Height is relative to the dock during flight
control. Pose records also carry WGS84 height. At release, the recorder compares Unreal's capture
counts with stored observations, waits up to five wall seconds for outstanding exports, and records
any shortfall in the `native_export` event. Native camera PNGs are published before their metadata.
The controller's two-second lease uses wall time. If the game thread stalls across the deadline,
the bridge checks an already queued renewal from the same world, session and next step. Its
issue time must fall inside the preceding lease and its validity window must still be open.
Otherwise Unreal releases control and initiates the native return.

### Rendering and frame pacing

The Darjeeling ridge material shades steep faces as exposed rock, blends vegetation on gentle
slopes and filters its strata with the projected pixel footprint. Its authored asset is
`/Game/AeroSentinel/World/Highlands/M_HighlandRidgeStrata`. To regenerate a missing asset, run
`Content/Python/generate_highland_materials.py` using the Editor Python plugin. Sensor cameras
queue a GPU staging copy at capture time and read it after its fence signals. Each camera has at
most two exports in flight. Backpressure keeps the timed annotation and records why it lacks an image.

The Windows launcher defaults to **Flight** at 1280 × 720 with a 65% main-view render scale.
It reduces indirect lighting, reflections, shadows, and cloud rendering for integrated GPUs.
Flight leaves both sensor cameras enabled and retains their capture resolutions. Use
`-NoCameraFrames` for a flight focused on telemetry. It skips the two extra scene renders while
scalar measurements and mission CSVs continue. Use `-Profile Balanced` for richer lighting or
`-Profile Project` to use your usual Unreal video settings.

Use the standalone launcher when operating the browser dashboard on the same screen. When using
Play in Editor in an already-open editor, turn off **Editor Preferences → Performance → Use Less
CPU when in Background** if switching to the dashboard slows the simulation. The `-InEditor`
Flight launch applies this setting for that editor process. Unreal limits how much simulation
time it advances on a very slow frame, so stabilizing frame delivery also stabilizes flight speed.

For an A/B check, close the active mission world and run the two commands separately. Both use
the same 1280 × 720 dock view, slow time, and set clear weather. Unreal writes frame timings in
`Saved/GraphicsProfile/<profile>/Saved/Profiling/CSV` and exits after the requested number of
frames. Exclude startup frames when comparing median and 95th-percentile frame times.

```powershell
& .\scripts\start_valley.ps1 -Offscreen -Profile Project -ProfileFrames 180
& .\scripts\start_valley.ps1 -Offscreen -Profile Flight -ProfileFrames 180
```

On 3 December 2026, a matched offscreen comparison on the Radeon 860M used 100 frames per
profile and compared the last 65. Median frame time fell from 58.39 ms with Project to 11.21 ms
with Flight. The 95th percentile fell from 285.70 ms to 33.99 ms. The stationary clear-weather
view isolates graphics load. Moving missions add changing scenery, weather, and camera captures.

The demonstration starts with the water-outage starter, waits for a bounded investigation, verifies
that early replay excludes the later incident, and exports a real paired benchmark and reports.

```powershell
.\.venv\Scripts\python.exe .\scripts\run_experiment_demo.py --seeds 2
```

Output goes to the ignored `runs/experiment-demo` directory. Each attempt creates new synthetic
records with unique IDs. Select them from the dashboard's recorded-run list. Pass `--seeds 10`
to compare ten paired seeds.

## Architecture and delivery notes

Scenario Studio and Missions send validated contracts to FastAPI. The numerical controller
applies actions and writes telemetry and evidence to the SQLite experiment journal. Incidents,
Replay, Experiments and exports read that journal. For Unreal, the mission worker exchanges
sequenced actions and receipts with the playable world over the local agent bridge. It joins
run-scoped sensor exports to that flight, preserving capture and first-available times. The
regional ingestion CLI remains available separately for historical data.

| Status | Source inventory |
| --- | --- |
| Existing | Python flood/fire demo, fixed route and battery logic, regional ingestion, storage and alerts, Unreal kinematic pawn and sensor records, Leaflet dashboard |
| Existing components now connected | Local Unreal agent bridge, native waypoint control, sensor exports and camera storage, numerical hazard and planner primitives, threshold and baseline analysis, optional learned-model adapters |
| New | Scenario revisions, run journal, mission worker, acknowledgements, health and incident evidence, causal replay, paired comparisons and reports |
| Engine or dependency work | Blueprint hazard art, terrain setup for other maps and optional learned-model checkpoints |

### Phase 1 · Records and timing

- **Behavior.** Runs snapshot scenario revision, seed, simulator version, model identities and
  mission configuration. The API stores timestamps, lifecycle transitions, commands and outcomes.
- **Source and contracts.** `aerosentinel_schemas.experiments` defines the v1 payloads.
  `ExperimentJournal` stores typed documents and an ordered per-run timeline. A recorded
  observation carries original capture UTC, arrival UTC, and capture and availability offsets.
- **Persistence.** SQLite migration `0002_experiments.sqlite.sql` adds journal tables without
  rewriting regional data. The local repository shares the default database file with the journal.
  Override with `AEROSENTINEL_EXPERIMENT_DB_PATH`. When the legacy app uses PostgreSQL, the
  single-host experiment journal still uses SQLite. Legacy regional data has no managed run ID.
- **Timing.** The numerical controller records an initial capture where due at 0 s. Each 1 s slice
  applies a queued command at its boundary, advances movement and distance-based energy, evaluates
  the configured hazard and weather at the new timestamp and position, captures due sensors, then
  computes health, detection and forecast. Wall-clock monotonic scheduling paces slices. If work
  falls behind, it keeps the one-step ordering and capture cadence. Wall UTC governs command
  expiry and audit times. Pause and playback controls in Replay never affect simulation time.
- **Checks and limits.** Integration tests exercise cadence, changing measured depth, duplicate
  commands, expired commands, SQLite restart recovery, and legacy compatibility. The runtime
  records interrupted runs as failed after restart. It does not silently reapply movement. A
  file lock backed by SQLite prevents multiple API processes from controlling the same journal.

### Phase 2 · Scenario Studio, missions and health

- **Behavior.** Edit, duplicate, validate, import or export scenario JSON. Pick hazard locations
  and eligible grid zones, generate or edit a mission route, preview its flight cost, and observe
  controller acknowledgements. Stop initiates return and then cancels. Investigation that cannot
  preserve reserve records a rejection and a separate return command.
- **Source and contracts.** `ScenarioWorld` and `MockDrone.move_for` implement the numerical run.
  Existing coverage planning supplies default waypoints. `SensorMonitor` classifies missing,
  stale, invalid, stepped and possibly stuck channels. Signatures and command leases are recorded
  by `MissionCommand` and `CommandAcknowledgement`.
- **Compatibility.** Existing `scripts/run_demo.py` and legacy API routes run independently.
  The mock flight model uses WGS84 horizontal positions and assumes flat terrain for AGL. It
  charges 4 percentage points per horizontal kilometre. Sensor noise and bias apply to the
  primary channel listed in the UI. A missing capture is counted without storing a zero reading.
  Flat, valid environmental readings can carry a possible-stuck warning and remain usable.
- **Checks and limits.** Tests cover outage-specific stale and recovery events, rejection and safe
  return, and immutable saved revisions. The same local file bridge supports managed missions
  and the standalone scenario script. Its lease grants control to one owner at a time.

### Phase 3 · Evidence, inference and replay

- **Behavior.** Group detections by run, zone and hazard. Inspect the contributing sample,
  measured value, threshold or model result, decision-time health, investigation log and operator
  acknowledgement. Review the data available at a selected replay instant. Replaying reads only.
- **Source and contracts.** `MissionRuntime` reuses `AlertEngine`, `ThresholdDetector` and
  `BaselineRiskModel`. Incident snapshots and acknowledgement transitions are timeline events.
  Forecasts use a separate inference event and do not create detection incidents. Baseline requires
  two recent water captures plus fresh rain and soil readings in the same zone. Missing features
  make the score unavailable. The baseline's 24-hour horizon and logit remain the original model.
- **Optional models.** Install `python[ml]`. For LSTM, set `AEROSENTINEL_LSTM_CHECKPOINT` to an
  existing `aerosentinel-risk/1` artifact. The adapter checks feature names, ordering, number
  of masked columns, timing, and normalization. Python supplies only directly corresponding
  features and masks absent Unreal-only channels and axes. Numerical-domain forecasts from an
  Unreal-trained checkpoint are illustrative until evaluated in that domain. Missing or
  incompatible checkpoints reject the launch with the configuration error.
- **YOLO.** To enable image detection on the existing Unreal ingestion path, set
  `AEROSENTINEL_INGEST_DETECTOR=yolo` and `AEROSENTINEL_YOLO_CHECKPOINT` before starting the API.
  It reads only uploaded RGB frames through the existing image store. The ingestion response
  reports inference errors. The numerical mission simulator provides scalar RGB/thermal proxies
  and rejects YOLO selection because it cannot provide an image. Legacy Unreal ingestion feeds
  Overview. Managed Unreal runs save their own camera images and scalar captures for Replay.
- **Checks and limits.** Tests cover missing model prerequisites and causal replay. This checkout
  has model metrics files but no checkpoint binaries, PyTorch or Ultralytics in the test
  environment. Real learned inference accuracy was not measured. Thermal Unreal frames retain
  the `false_colour` label.

### Phase 4 · Adaptive patrol, benchmarks and exports

- **Behavior.** Compare candidate strategies/model selections on paired seeds across selected
  held-out scenarios. Inspect
  the chosen destination and its score contributions. Export a standalone HTML report,
  including the planned and executed paths, and its machine-readable JSON counterpart.
- **Source and contracts.** `adaptive.py` ranks observable candidates using revisit age,
  recent risk, measured change, sensor uncertainty, incident verification and travel/energy.
  The target is held until it is reached and its commitment interval expires. `BenchmarkResult`
  persists per-run measurements and failures. `experiment_evaluation.py` specifies one-to-one
  detection matching and the forecast threshold rule. Truth is passed to evaluation only.
- **Metrics.** Precision uses matched alerts over unique emitted incidents. Recall includes all
  configured onsets during the evaluation period, including missed events in runs with early
  returns or failures. Delay and lead time use only matched events, alongside match counts.
  Reports include actual simulated time, false alert rate, zones visited, flown distance, energy,
  investigation completion, sensor availability, latency, and variation over scenario/seed pairs.
  Headline counts include every recorded run for each configuration. Empty
  denominators use JSON null. Configured rates and measured latency have separate units.
- **Training isolation.** Numerical evaluation-only scenarios are excluded from the legacy
  training scripts' default data paths. Keep benchmark seeds and configurations out of any
  manually assembled training data. Existing temporal splits separate scenario IDs where possible
  and purge overlapping input and forecast intervals for a chronological single-scenario split.
- **Checks and limits.** API integration tests run a paired comparison and check denominator
  counts and report export. No PDF exporter is included. The numerical evaluation assumes a
  flat map and the configured maximum hazard radius for spatial matching.

## Unreal Editor and configuration

Work in the tracked `unreal/AeroSentineal 5.8 - 5` project. Keep its module spelling. Use the
[Windows Unreal walkthrough](../README.md#play-the-darjeeling-highlands-on-windows) for the
engine, modules and map. For a local scenario configuration check, use the following setup.

1. Build the `AeroSentinealEditor` target and open `L_AeroValley`. The level needs a
   working GeoReferencingSystem, visible terrain collision, one docked `AAeroDronePawn`,
   zone volumes and, for weather, an `AAeroWeatherDirector`.
2. To author visuals, create Blueprint children of **AeroFloodActor** and **AeroFireActor**.
   Set **Project Settings → Game → AeroSentinel Simulation → Scenario** actor classes to these
   children. Assign the flood water mesh/component material and fire visual assets on the
   children. The native auto-spawner and configured scenario loader resolve these class
   settings. Leave the classes blank to use native actor defaults. Avoid hand-placed active
   hazards during an isolated comparison.
3. Create or edit a Scenario Studio definition whose hazard coordinates fall inside the
   active map's loaded terrain and export its JSON. The Darjeeling map profile uses an origin
   near 27.05° N, 88.26° E. Check the actual map origin before choosing coordinates.
4. Start Play in one level instance. Wait for terrain and the dock to initialise. Close any
   other client that writes the same local `Simulation/AgentBridge/action.json`. Run the
   script from the repository root.

   ```powershell
   .\.venv\Scripts\python.exe .\scripts\run_unreal_scenario.py .\path\to\scenario.json --step-seconds 5
   ```

5. Check the matching run ID in the script acknowledgement and in generated sensor records.
   Inspect the flood actor's surface height and water-level record as the scenario develops.
   An HTTP acknowledgement from the regional ingestion API is independent of this file
   bridge. Inspect the bridge response for unsupported parameters and validation failures.

The local bridge applies flood/fire centre, phase durations, radius and depth/intensity to
spawned actors. It applies the preset and static weather overrides where a director exists,
sensor sampling cadence, and water noise, bias and dropout/outage. Native authored zones,
fixed storm wind, unsupported non-water sensor faults, and the local step pacing are reported
in the bridge acknowledgement. AGL in the numerical planner, Unreal altitude above home,
and WGS84 ellipsoidal height in Unreal geolocation are distinct fields/frames.

The Unreal clock advances in slices of at most 50 ms. Drone movement, energy and
environment updates precede due sensor captures. The file bridge advances each accepted
action before returning its observation. It uses real-time command leases, rejects stale
startup files, prevents a concurrent owner from taking over an active lease, and
returns control to the native return controller after release or expiry. Frame overload
slows simulated time. Render cameras skip multiple due captures in one engine frame and
count the skips. Ground-truth recording follows the same updated world state. Logical
comparisons should allow up to one numerical time slice or Unreal simulation slice for
phase/capture rounding and handle missed Unreal frame captures explicitly. Logical
reproduction assumes the same map and versions, and rendered frames vary with machine and
engine settings.

### Verification commands

The repository suite passed with 64 tests and four skips for optional dependencies. Ruff, the
Vite production build, and both legacy numerical demos passed. Browser checks covered scenario
save, mission launch, telemetry, an applied command, the incident timeline, replay scrubbing,
and comparison results. The demonstration completed 20 synthetic runs across ten paired seeds
and wrote its HTML and JSON reports.

The `AeroSentinealEditor` target compiled on UE 5.8. A headless `L_AeroValley` run
acknowledged a configured flood and its steps through the file bridge. Its water exports
contained 12 distinct one-second captures, two scheduled missing readings at seconds 7 and 8,
a 1.20 m peak, and 0.03 m configured noise standard deviation. This check used
`-nullrhi`. That historical check exercised numeric sensors only.

On 2 December 2026, two rendered UE 5.8.4 flights completed on `L_AeroValley` through the
managed API. In the 1× run `valley-e25d59f5dd16`, native receipts acknowledged start, investigate,
resume and return. The drone flew 53.14 m in 18.07 simulated seconds, climbed to 12.0 m above
home and docked at 0.0 m. The recorder received all 47 native captures, including six RGB and four
false-colour frames. Four missing water samples were recorded during the scheduled outage. After
the API restarted with Unreal closed, dashboard replay displayed 640 × 480 RGB, 320 × 240
false-colour, water-sensor recovery, an incident with measured evidence and all four command
receipts. Scrubbing to takeoff showed the docked pose and no incident or sensor capture.
Pressing End and reopening its bookmark returned to the final docked pose at exactly
18.069765090942383 simulated seconds. The five replay tests also cover delayed frames,
command history and the fractional final scrubber position.

A separate flight launched from the browser reproduced an intermittent lease timeout during a
render hitch. The saved failed run is `run-375085e4-7f38-459a-8e83-0109ef4c652e`. The timing
change above compiled. Windows Application Control blocked the module on the subsequent graphical
and automation launches (error 4551, before the level loaded). Runtime verification of the queued
renewal and the matched graphics-profile comparison require an administrator-approved module.
See the [Windows build instructions](../README.md#play-the-darjeeling-highlands-on-windows).

The earlier camera-enabled flight `valley-2a2782c5a96e` produced a 240-frame D3D12 CSV on a
Radeon 860M at 1280 × 720, with 75% main-view render scale. The last 100 consecutive frames had
a median frame time of 56.20 ms and a 95th percentile of 351.68 ms. GPU times were 53.04 ms and
293.54 ms respectively. See the [matched Flight profile comparison](#rendering-and-frame-pacing)
for the later stationary graphics test.

```powershell
.\.venv\Scripts\python.exe -m pytest packages/schemas/tests python/tests integration/tests -q
.\.venv\Scripts\ruff.exe check packages python integration scripts
npm.cmd --prefix dashboard run build
node --experimental-strip-types --test dashboard/tests/replayTimeline.test.mjs
```
