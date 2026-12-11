from __future__ import annotations

import json
from datetime import datetime, timezone

from aerosentinel.autonomy.experiment_evaluation import report
from aerosentinel.autonomy.unreal_telemetry import NativeTelemetry
from aerosentinel.geosim.starters import STARTERS
from aerosentinel.intelligence.mission_models import MissionModels
from aerosentinel.storage.experiments import ExperimentJournal
from aerosentinel.storage.image_store import LocalImageStore
from aerosentinel_schemas import GeoPoint, SensorType
from aerosentinel_schemas.experiments import ExperimentRun, MissionPlan, SensorConfiguration


def telemetry(tmp_path, sensors=(SensorType.WATER_LEVEL, SensorType.RGB)):
    plan = MissionPlan()
    models = MissionModels(plan)
    scenario = STARTERS[0].model_copy(update={"sensors": {
        sensor: SensorConfiguration(interval_s=1) for sensor in sensors
    }})
    run = ExperimentRun(id="run-native", scenario=scenario, plan=plan, simulator="unreal", simulator_version="test",
                        simulation_epoch=datetime(2026, 6, 1, tzinfo=timezone.utc),
                        detector=models.detector_identity, risk_model=models.risk_identity)
    return NativeTelemetry(run, tmp_path, ExperimentJournal(":memory:"), LocalImageStore(tmp_path / "media"))


def capture(native, sensor, seconds, **fields):
    directory = native.directories[sensor]
    directory.mkdir(parents=True, exist_ok=True)
    record = {"schema": "aero.sensor_record/1", "sensor": directory.parents[1].name, "scenario_elapsed_s": seconds,
              "scenario_seed": native.run.scenario.seed, "scenario_run_id": native.run.id, "sample_index": seconds,
              "drone_id": native.run.plan.drone_id, "utc_iso": f"2026-06-01T00:00:{seconds:02d}Z",
              "pose": {"wgs84": {"latitude": 27.038, "longitude": 88.264, "altitude_m": 1900}},
              "ground_truth": {"water_depth_cm": 999}, **fields}
    path = directory / f"sample-{seconds}.json"
    path.write_text(json.dumps(record), encoding="utf8")
    return path


def by_sensor(native, time, sensor=SensorType.WATER_LEVEL):
    return next(item for item in native.health(time) if item.sensor == sensor)


def test_native_dropout_stale_recovery_and_causal_replay(tmp_path):
    native = telemetry(tmp_path)
    wet = SensorType.WATER_LEVEL
    capture(native, wet, 1, water_level={"water_depth_cm_measured": 123, "water_depth_cm_ground_truth": 999})
    capture(native, wet, 2, water_level={"dropout": True, "water_depth_cm_ground_truth": 999})
    capture(native, wet, 5, water_level={"water_depth_cm_measured": 112})
    assert [obs.readings for obs in native.poll(1)] == [{"water_depth_m": 1.23}]
    assert native.poll(2) == []
    assert by_sensor(native, 2).dropout == 1
    assert by_sensor(native, 2).last_capture_at.second == 2
    assert by_sensor(native, 3).status == "stale"
    assert by_sensor(native, 3).missing == 2
    assert by_sensor(native, 3, SensorType.RGB).status == "unavailable"
    assert native.poll(4) == []
    assert len(native.poll(5)) == 1
    assert by_sensor(native, 5).status == "good"
    capture(native, wet, 3, water_level={"water_depth_cm_measured": 0})
    assert native.poll(6, force=True) == []
    assert by_sensor(native, 6).last_capture_at.second == 5
    early = native.journal.observations(native.run.id, 3)
    assert [row.observation.readings for row in early] == [{"water_depth_m": 1.23}, {}]
    late = native.journal.observations(native.run.id, 6)[-1]
    assert late.capture_sim_s == 3 and late.available_sim_s == 6
    assert late.observation.readings == {"water_depth_m": 0.0}
    assert len(native.journal.observations(native.run.id, 100)) == 4


def test_native_camera_annotation_without_a_frame_is_missing_not_a_reported_dropout(tmp_path):
    native = telemetry(tmp_path)
    capture(native, SensorType.RGB, 1, camera={"width": 640, "height": 480})
    assert native.poll(1) == []
    health = by_sensor(native, 1, SensorType.RGB)
    assert health.status == "unavailable" and health.missing == 1 and health.dropout == 0
    assert "no measured reading or frame" in health.reason


def test_long_native_run_accepts_final_sensor_capture_within_one_ack_clock_ulp(tmp_path):
    native = telemetry(tmp_path)
    capture(native, SensorType.WATER_LEVEL, 1, scenario_elapsed_s=2500.00010, water_level={"water_depth_cm_measured": 80})
    capture(native, SensorType.WATER_LEVEL, 2, scenario_elapsed_s=2500.00100, water_level={"water_depth_cm_measured": 82})
    assert len(native.poll(2500)) == 1
    first = native.journal.observations(native.run.id, 2500)[0]
    assert first.capture_sim_s == first.available_sim_s == 2500


def test_native_scope_frames_and_flight_altitudes(tmp_path):
    native = telemetry(tmp_path)
    capture(native, SensorType.WATER_LEVEL, 1, scenario_run_id="another-run")
    path = capture(native, SensorType.RGB, 1, frame_file="front.png")
    capture(native, SensorType.RGB, 2, frame_file="../other.png")
    assert native.poll(2) == []
    (path.parent / "front.png").write_bytes(b"\x89PNG\r\n\x1a\nframe")
    frames = native.poll(3, force=True)
    assert len(frames) == 0  # Frame arrived after its freshness limit; still available in replay.
    assert native.journal.observations(native.run.id, 2) == []
    frame = native.journal.observations(native.run.id, 3)[0].observation
    assert native.images.get(frame.image_uri.removeprefix("/media/"))[1] == "image/png"
    assert len(native.journal.events(native.run.id, 3, kinds=("sensor_record_error",))) == 2
    pose = GeoPoint(lat=27.038, lon=88.264, alt_m=1900)
    at = native.run.simulation_epoch
    native.record_pose(0, position=pose, altitude_above_home_m=0, mode="Docked", captured_at=at, battery_pct=98.5)
    native.record_pose(3, position=pose.model_copy(update={"alt_m": 1904}), altitude_above_home_m=4,
                       mode="Patrolling", captured_at=at, battery_pct=98.0, bridge_step=3)
    poses = native.journal.events(native.run.id, 3, kinds=("telemetry",))
    assert len(native.journal.events(native.run.id, 2, kinds=("telemetry",))) == 1
    assert poses[-1].data["position"]["alt_m"] == 1904
    assert poses[-1].data["altitude_above_home_m"] == 4
    assert poses[-1].data["distance_m"] == 4
    assert poses[-1].data["bridge_step"] == 3
    summary = report(native.run.model_copy(update={"sim_s": 3}), native.journal)
    assert summary["metrics"]["energy_pct"] == 0.5
    assert "RGB frames available in the recorded flight: 1." in summary["limitations"]


def test_native_seismic_records_are_ingested_without_ground_truth(tmp_path):
    native = telemetry(tmp_path, sensors=(SensorType.SEISMIC,))
    capture(
        native,
        SensorType.SEISMIC,
        1,
        seismic={
            "seismic_intensity_ground_truth": 0.9,
            "seismic_intensity_measured": 0.65,
        },
    )

    observations = native.poll(1)

    assert len(observations) == 1
    assert observations[0].sensor is SensorType.SEISMIC
    assert observations[0].readings == {"seismic_intensity": 0.65}
    assert by_sensor(native, 1, SensorType.SEISMIC).status == "good"
