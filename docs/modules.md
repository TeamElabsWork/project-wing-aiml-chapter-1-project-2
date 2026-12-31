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
| B3 | 3D world | `unreal/AeroSentineal 5.8 - 5/Content`, `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/World` | Gangtok hillside from OpenStreetMap and Copernicus heights: terrain, buildings, roads, streams, forest and drone dock | [Rebuild, edit and check the world](world-builder.md) |
| B4 | Scenario engine | `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Disaster` | Simplified time-evolving disaster simulation with ground-truth export | Calibrate and validate individual hazard models |
| B5 | Virtual sensors | `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Sensors` | RGB, thermal, water-level, rainfall, soil-moisture, weather, gas, and telemetry records | Calibrate virtual sensors against target hardware |
| C1 | Drone interfaces | `python/src/aerosentinel/autonomy/`, `unreal/AeroSentineal 5.8 - 5/Source/AeroSentineal/Drone` | Mock patrol, one-way telemetry ingestion, bidirectional session-scoped control for the Unreal simulation, and a PPO trainer that runs its own headless simulation | Add a separate ROS 2/PX4 SITL adapter when that toolchain is selected |
| C2 | Dock & battery | `python/src/aerosentinel/autonomy/dock.py` | Simulated docking, charging, readiness thresholds, and optional cycle-based capacity fade (`BatteryHealth`) | Calibrate `BatteryHealth` fade against real cells (Plan 2); physical dock behaviour |
| C3 | Scheduler | `python/src/aerosentinel/autonomy/scheduler.py` | Simulated patrol scheduling with battery-aware route trimming; `scheduler_multi.py` shares one drone and dock across regions (due-time then priority ordering, region-specific worlds, failing regions parked) | Wall-clock orchestration; multi-drone fleets |
| C4 | Patrol planner | `python/src/aerosentinel/autonomy/planner.py` | Validated deterministic lawn-mower routes; `planner_advanced.py` adds circular no-fly-zone detours, wind-aware leg costs, and risk-weighted sampling; schedulers accept an injected planner | Terrain-aware altitude planning; non-circular no-fly shapes; validate wind model against flight data |
| C5 | Investigation | `python/src/aerosentinel/autonomy/investigation.py` | Approach/orbit/verify flow with battery reserve checks; the scheduler ranks geolocated detections by value per battery, re-plans from live battery, and reports deferred targets and waypoints | Tune prioritization and verify investigation behavior in Unreal |
| D1 | Detection | `python/src/aerosentinel/perception/detection.py`, `train_yolo.py`, `datagen/unreal_collect.py`, `scripts/train_synthetic_yolo.py` | Scalar/threshold detections, optional YOLO inference, and training on labelled Unreal frames or synthetic scenes. Unreal labels have no smoke class | Obtain representative labeled UAV imagery and validate detection performance |
| D2 | Measurement | `python/src/aerosentinel/perception/measurement.py` | Scalar water, fire, landslide, smoke, and crack measurements; `segmentation.py` adds colour segmentation with GSD-calibrated flood/fire area and boundary uncertainty | Re-tune thresholds on Unreal camera output and real imagery; depth estimation |
| D3 | Trend & anomaly | `python/src/aerosentinel/intelligence/trend.py` | Statistical anomaly methods and per-zone analysis over stored observations | Evaluate thresholds against labeled historical data |
| D4 | Risk predictor | `python/src/aerosentinel/intelligence/risk.py`, `risk_lstm.py`, `risk_xgboost.py`, `train_risk.py`, `scripts/train_synthetic_risk.py` | Baseline flood score, LSTM and XGBoost training on Unreal sensor data, and a synthetic-only held-out-seed LSTM workflow | Validate temporal predictions on representative multi-hazard and field data |
| D5 | Alert engine | `python/src/aerosentinel/intelligence/alerts.py` | Alert generation, deduplication/escalation, API acknowledgement; `notifications.py` adds stale-alert resolution and JSONL/webhook/callback channels notified on creation, escalation, and resolution only | Per-channel severity routing; acknowledgement-aware escalation |
| E1 | Dashboard | `dashboard/` | React map, risk, alert acknowledgement, observation history, zone sensor time-series chart, live drone marker/fleet status, D3 image anomaly tab, API-key & protected media support, and proxied WebSocket alert delivery | Connect live operator multi-drone fleet controls when C3 multi-drone ships |
| E2 | Integration/QA | `integration/`, CI, compose, `scripts/` | Backend tests, live API/WS/auth/DLQ/notification e2e tests, local demo/bridge, Docker Compose full stack (`db`, `objects`, `api`, `dashboard`), and Python + dashboard build/test CI checks | Validate Unreal build/run, PostgreSQL deployment, and MinIO image flow in live containers |

## Known MVP boundaries

- The selected local telemetry path is Unreal sensor JSON exports -> `scripts/ingest_unreal_records.py`
  -> FastAPI -> persistent repository -> dashboard. A separate file bridge supports bidirectional
  Unreal control. ROS 2/PX4 and physical flight control are deferred; see
  [ADR 0001](adr/0001-middleware.md).
- Flood risk remains a baseline operational score, not a validated forecast. The synthetic LSTM
  and YOLO workflows are pipeline smoke tests only; their models are explicitly non-deployable.
- PPO training, resuming, and evaluation run against `L_Gangtok`; see [ml-training.md](ml-training.md) for the measured result.
- Image detections require optional ML dependencies and weights. The synthetic YOLO model does
  not validate performance on Unreal camera output or real imagery.
- MinIO image uploads are supported by the API and Unreal file bridge, but service-level deployment
  validation remains outstanding.
- The Unreal project has not been built or run as part of the automated CI workflow.
- Dashboard missions and PPO training have both been run against the real level by hand, not in CI.
