# Contracts (frozen set, section 1.2)
Source of truth: `packages/schemas/src/aerosentinel_schemas/models.py`. All models are immutable, reject unknown fields,
use WGS84 (`GeoPoint`, alt in metres AGL), timezone-aware UTC timestamps, and the IDs `region-xxx` / `region-xxx/z-yy`.

| Contract | Produced by | Consumed by |
|---|---|---|
| Observation | C1 drone `capture` | A3, D1, D3 |
| Detection | D1 | D2, D5 |
| Measurement | D2 | D5 |
| AnomalyEvent | D3 | C5, D5 |
| VerifiedAnomaly | C5 | D5 |
| RiskScore | D4 | D5, A4 |
| Alert | D5 | A4, E1 |
| Route | C4 | C3 |
| MissionRequest | C3 / operator | C4, C5 |
| DroneInterface | C1 implementations | C3, C5 |

Change process: see CONTRIBUTING.md. Python is canonical; export JSON Schema for the dashboard with
`python scripts/export_json_schema.py`.
# Experiment contracts

Schema package 0.2.0 adds `aero.scenario/1`, `aero.experiment/1`, and `aero.benchmark/1`.
See the [experiment architecture and timing policy](experiments.md) and the checked-in JSON Schema
definitions for `ScenarioDefinition`, `ExperimentRun`, `MissionPlan`, `MissionCommand`,
`CommandAcknowledgement`, `MissionEvent`, `SensorHealth`, `RecordedObservation`, `IncidentEvidence`,
and `BenchmarkResult`.

`RecordedObservation` wraps the unchanged `Observation` contract with the owning run, capture
time, and availability time. Existing observations without this envelope remain available through
regional ingestion/history. Scenario revisions are immutable in run snapshots and replaceable
through optimistic revision checks in Scenario Studio.

Managed Unreal sensor positions use WGS84 ellipsoidal height in `position.alt_m`.
The native telemetry event carries that datum and a separate `altitude_above_home_m`.
The v1 mission plan's `altitude_agl_m` field represents a native height command above
the dock on this adapter. Missions labels it accordingly. The numerical simulator uses
flat-terrain AGL.

The local Unreal mission heartbeat uses `aero.mission-bridge/1`. Playable worlds advertise
a new instance ID on startup. The bridge checks that ID, owner, session and increasing step
number, and echoes the command ID and native pose in its receipt. Terminal receipts include
per-sensor capture counts for reconciliation with the journal. Historical runs use their stored
events and media when the bridge is offline.

Unreal sensor records and run manifests carry `scenario_engine_version`. Version `"2"` uses realised
severity for hazard physics and labels; keep datasets from different scenario-engine versions
separate when training or evaluating models.
