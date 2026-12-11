# Module map and status
This status describes the runnable local simulation MVP. It does not imply flight
readiness, calibrated disaster prediction, or validation against real-world data.

| ID | Module | Location | Status | First real work |
|---|---|---|---|---|
| A1 | Schemas & contracts | `packages/schemas` | Versioned Pydantic contracts, validation tests, generated JSON Schema | Review and freeze v1.0 |
| A2 | Data storage | `python/src/aerosentinel/storage/` | Persistent SQLite by default; PostgreSQL/PostGIS/Timescale repository, SQL migration, and local/MinIO image API | Validate PostgreSQL and MinIO services in deployment |
| A3 | Ingestion | `python/src/aerosentinel/ingestion/`, `scripts/ingest_unreal_records.py` | Validated REST ingestion, resumable Unreal JSON-file-to-REST adapter with optional image upload, and an API-wired SQLite dead-letter queue (invalid rows quarantined; storage failures reported as deferred and replayed with capped exponential backoff) | Validate PostgreSQL-backed retries and operational recovery |
| A4 | Backend API | `python/src/aerosentinel/api/` | Region, observation, risk, alert, health, anomaly, acknowledgement, and WebSocket endpoints; optional API-key protection; configured alert notifications and background stale-alert resolution | Harden key lifecycle, rate limits, and production deployment |
| B1 | Geo-simulator | `python/src/aerosentinel/geosim/` | Seeded flood/fire scenarios and zone-based geo simulation | Calibrate terrain and environmental processes |
| B2 | Synthetic data | `python/src/aerosentinel/datagen/` | Exports months of production-schema observations with flood and fire labels and disjoint scenario splits | Validate model performance using observed sensor data |
| B3 | 3D world | `unreal/AeroSentineal 5.8 - 5/Content`, `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/World` | World Partition Landscape with river, roads, bridges, village, and drone dock | [Inspect, edit, and validate AeroValley](world-builder.md) |
| B4 | Scenario engine | `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Disaster` | Simplified time-evolving disaster simulation with ground-truth export | Calibrate and validate individual hazard models |
| B5 | Virtual sensors | `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Sensors` | RGB, thermal, water-level, rainfall, soil-moisture, weather, gas, and telemetry records | Calibrate virtual sensors against target hardware |
| C1 | Drone interfaces | `python/src/aerosentinel/autonomy/`, `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Drone` | Mock patrol, one-way telemetry ingestion, and bidirectional session-scoped control for kinematic Unreal simulation | Validate Unreal editor integration; add a separate ROS 2/PX4 SITL adapter when that toolchain is selected |
| C2 | Dock & battery | `python/src/aerosentinel/autonomy/dock.py` | Simulated docking, charging, readiness thresholds, and optional cycle-based capacity fade (`BatteryHealth`) | Calibrate `BatteryHealth` fade against real cells (Plan 2); physical dock behaviour |
| C3 | Scheduler | `python/src/aerosentinel/autonomy/scheduler.py` | Simulated patrol scheduling with battery-aware route trimming; `scheduler_multi.py` shares one drone and dock across regions (due-time then priority ordering, region-specific worlds, failing regions parked) | Wall-clock orchestration; multi-drone fleets |
| C4 | Patrol planner | `python/src/aerosentinel/autonomy/planner.py` | Validated deterministic lawn-mower routes; `planner_advanced.py` adds circular no-fly-zone detours, wind-aware leg costs, and risk-weighted sampling; schedulers accept an injected planner | Terrain-aware altitude planning; non-circular no-fly shapes; validate wind model against flight data |
| C5 | Investigation | `python/src/aerosentinel/autonomy/investigation.py` | Approach/orbit/verify flow with battery reserve checks; the scheduler ranks geolocated detections by value per battery, re-plans from live battery, and reports deferred targets and waypoints | Tune prioritization and verify investigation behavior in Unreal |
| D1 | Detection | `python/src/aerosentinel/perception/detection.py`, `train_yolo.py`, `scripts/train_synthetic_yolo.py` | Scalar/threshold detections, optional YOLO inference, and a synthetic-only training/evaluation workflow | Obtain representative labeled UAV imagery and validate detection performance |
| D2 | Measurement | `python/src/aerosentinel/perception/measurement.py` | Scalar water, fire, landslide, smoke, and crack measurements; `segmentation.py` adds colour segmentation with GSD-calibrated flood/fire area and boundary uncertainty | Re-tune thresholds on Unreal camera output and real imagery; depth estimation |
| D3 | Trend & anomaly | `python/src/aerosentinel/intelligence/trend.py` | Statistical anomaly methods and per-zone analysis over stored observations | Evaluate thresholds against labeled historical data |
| D4 | Risk predictor | `python/src/aerosentinel/intelligence/risk.py`, `risk_lstm.py`, `train_risk.py`, `scripts/train_synthetic_risk.py` | Baseline flood score, Unreal temporal training pipeline, and a synthetic-only held-out-seed LSTM workflow | Validate temporal predictions on representative multi-hazard and field data |
| D5 | Alert engine | `python/src/aerosentinel/intelligence/alerts.py` | Alert generation, deduplication/escalation, API acknowledgement; `notifications.py` adds stale-alert resolution and JSONL/webhook/callback channels notified on creation, escalation, and resolution only | Per-channel severity routing; acknowledgement-aware escalation |
| E1 | Dashboard | `dashboard/` | React map, risk, alert acknowledgement, observation history, anomaly panel, live refresh, and proxied WebSocket alert delivery | Add live drone position and richer time-series views |
| E2 | Integration/QA | `integration/`, CI, compose, `scripts/` | Backend tests, local demo/bridge, and Python + dashboard CI checks | Validate Unreal build/run, PostgreSQL deployment, and MinIO image flow |

## Known MVP boundaries

- The selected local telemetry path is Unreal sensor JSON exports -> `scripts/ingest_unreal_records.py`
  -> FastAPI -> persistent repository -> dashboard. A separate file bridge supports bidirectional
  kinematic Unreal control. ROS 2/PX4 and physical flight control are deferred; see
  [ADR 0001](adr/0001-middleware.md).
- Flood risk remains a baseline operational score, not a validated forecast. The synthetic LSTM
  and YOLO workflows are pipeline smoke tests only; their models are explicitly non-deployable.
- PPO training and saved-policy evaluation code is available, including a same-seed random-action
  baseline. Training has deliberately not been run; neither trained behavior nor Unreal policy
  execution has been validated.
- Image detections require optional ML dependencies and weights. The synthetic YOLO model does
  not validate performance on Unreal camera output or real imagery.
- MinIO image uploads are supported by the API and Unreal file bridge, but service-level deployment
  validation remains outstanding.
- The Unreal project has not been built or run as part of the automated CI workflow.
- Rendered sensor capture and the full Unreal-to-dashboard / PPO-to-Unreal runtime pipelines
  remain unverified in this environment.
