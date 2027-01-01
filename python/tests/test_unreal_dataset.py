import json
from pathlib import Path

import numpy as np
import pytest
from aerosentinel.intelligence.unreal_dataset import (
    FEATURE_NAMES,
    HAZARD_NAMES,
    INPUT_NAMES,
    UnrealDatasetError,
    build_training_windows,
    load_unreal_dataset,
    split_training_windows,
)


def _write_sensor(
    root: Path,
    seconds: int,
    *,
    run_id: str = "run-a",
    seed: int = 7,
    phase: str = "Idle",
    drone: str = "DRN-001",
    x: float = 1000,
) -> None:
    directory = root / "Rainfall" / drone / run_id
    directory.mkdir(parents=True, exist_ok=True)
    record = {
        "schema": "aero.sensor_record/1",
        "drone_id": drone,
        "scenario_run_id": run_id,
        "scenario_seed": seed,
        "sensor": "Rainfall",
        "sample_index": seconds // 5,
        "sim_seconds": seconds,
        "region": {"region_id": "RiverFloodplain"},
        "pose": {"engine_location_cm": {"x": x, "y": 2000, "z": 0}},
        "rainfall": {
            "rainfall_mm_per_hour_ground_truth": 70.0,
            "rainfall_mm_per_hour_measured": 12.0 + seconds / 1000,
            "dropout": False,
        },
        "ground_truth": {"disaster_type": "Flood" if phase != "Idle" else "None", "disaster_phase": phase},
    }
    (directory / f"rainfall_{seconds:04d}.json").write_text(json.dumps(record), encoding="utf-8")


def _write_timeline(
    root: Path,
    *,
    run_id: str = "run-a",
    seed: int = 7,
    end_seconds: int = 600,
) -> None:
    directory = root / "GroundTruth" / "DRN-001" / run_id
    directory.mkdir(parents=True, exist_ok=True)
    lines = []
    for seconds in range(0, end_seconds + 1, 5):
        lines.append(json.dumps({
            "schema": "aero.disaster_timeline/1",
            "scenario_run_id": run_id,
            "scenario_seed": seed,
            "sim_seconds": seconds,
            "disaster_type": "Flood",
            "disaster_phase": "Developing" if seconds >= 300 else "Idle",
            "affected_radius_cm": 5000 if seconds >= 300 else 0,
            "origin_cm": {"x": 1000, "y": 2000, "z": 0},
        }))
    (directory / "disaster_timeline.jsonl").write_text("\n".join(lines), encoding="utf-8")


def test_loader_uses_measured_sensor_values_and_only_active_truth(tmp_path):
    _write_sensor(tmp_path, 10)
    dataset = load_unreal_dataset(tmp_path)

    record = dataset.records[0]
    assert record.features[0] == pytest.approx(12.01)
    assert record.active_hazards == frozenset()
    assert dataset.sensor_files_read == 1


def test_legacy_seed_is_not_joined_to_a_shorter_unrelated_timeline(tmp_path):
    _write_sensor(tmp_path, 1000)
    _write_timeline(tmp_path)
    record_path = next((tmp_path / "Rainfall").rglob("*.json"))
    record = json.loads(record_path.read_text(encoding="utf-8"))
    record.pop("scenario_run_id")
    record.pop("scenario_seed")
    record_path.write_text(json.dumps(record), encoding="utf-8")

    dataset = load_unreal_dataset(tmp_path)

    assert dataset.records[0].scenario_id == "run-a:unseeded"


def test_unreal_timeline_builds_early_warning_windows_without_current_hazard_leakage(tmp_path):
    for seconds in range(0, 601, 5):
        _write_sensor(tmp_path, seconds, phase="Developing" if seconds >= 300 else "Idle")
    _write_timeline(tmp_path)
    dataset = load_unreal_dataset(tmp_path)

    windows = build_training_windows(
        dataset,
        window_steps=4,
        horizon_seconds=30,
        max_gap_seconds=10,
        max_staleness_seconds=10,
    )

    flood_index = HAZARD_NAMES.index("flood")
    assert windows.features.shape[1:] == (4, 20)
    assert windows.targets[:, flood_index].sum() > 0
    assert np.all(windows.targets[:, HAZARD_NAMES.index("fire")] == 0)
    assert np.all(windows.sample_times < 300)


def test_drones_that_fly_together_are_separate_series_of_one_scenario(tmp_path):
    for seconds in range(0, 601, 5):
        _write_sensor(tmp_path, seconds)
        _write_sensor(tmp_path, seconds, drone="DRN-001-2", x=40_000)
    _write_timeline(tmp_path)
    windows = build_training_windows(load_unreal_dataset(tmp_path), window_steps=3, horizon_seconds=60.0)
    assert len(set(windows.scenario_ids)) == 1 and len(set(windows.series_ids)) == 2
    x = windows.features[:, -1, FEATURE_NAMES.index("position_x_km")]
    assert sorted(set(np.round(x, 3).tolist())) == pytest.approx([0.01, 0.4])  # never their average
    flood = windows.targets[:, HAZARD_NAMES.index("flood")]
    assert flood[x < 0.2].any() and not flood[x > 0.2].any()


def test_loader_uses_local_ground_truth_after_timeline_coverage_ends(tmp_path):
    for seconds in range(0, 601, 5):
        _write_sensor(tmp_path, seconds, phase="Developing" if seconds >= 300 else "Idle")
    _write_timeline(tmp_path, end_seconds=200)

    windows = build_training_windows(
        load_unreal_dataset(tmp_path),
        window_steps=4,
        horizon_seconds=30,
        max_gap_seconds=10,
        max_staleness_seconds=10,
    )

    assert windows.targets[:, HAZARD_NAMES.index("flood")].sum() > 0


def test_scenario_split_keeps_seeds_disjoint():
    from aerosentinel.intelligence.unreal_dataset import TrainingWindows

    windows = TrainingWindows(
        features=np.zeros((8, 2, 20), dtype=np.float32),
        targets=np.zeros((8, 4), dtype=np.float32),
        scenario_ids=("run-a:1",) * 4 + ("run-b:2",) * 4,
        series_ids=("zone-a",) * 8,
        sample_times=np.arange(8, dtype=np.float64),
        input_start_times=np.arange(8, dtype=np.float64) - 1,
        forecast_end_times=np.arange(8, dtype=np.float64) + 1,
    )

    train_indices, validation_indices, strategy = split_training_windows(windows, seed=3)

    assert strategy == "scenario_seed"
    assert set(windows.scenario_ids[i] for i in train_indices).isdisjoint(
        windows.scenario_ids[i] for i in validation_indices
    )


def test_single_scenario_split_purges_overlapping_forecast_windows():
    from aerosentinel.intelligence.unreal_dataset import TrainingWindows

    sample_times = np.arange(30, dtype=np.float64)
    windows = TrainingWindows(
        features=np.zeros((30, 2, 20), dtype=np.float32),
        targets=np.zeros((30, 4), dtype=np.float32),
        scenario_ids=("run-a:7",) * 30,
        series_ids=("run-a:7/Forest",) * 30,
        sample_times=sample_times,
        input_start_times=sample_times - 3,
        forecast_end_times=sample_times + 5,
    )

    train_indices, validation_indices, strategy = split_training_windows(windows)

    assert strategy == "chronological_purged"
    assert windows.forecast_end_times[train_indices].max() < windows.input_start_times[validation_indices].min()


def test_training_rejects_selected_hazards_without_positive_examples(tmp_path):
    from aerosentinel.intelligence.train_risk import train_from_unreal

    for seconds in range(0, 601, 5):
        _write_sensor(tmp_path, seconds, phase="Developing" if seconds >= 300 else "Idle")
    _write_timeline(tmp_path)

    with pytest.raises(UnrealDatasetError, match="no positive examples for fire"):
        train_from_unreal(
            data=tmp_path,
            output=tmp_path / "risk.pt",
            window_steps=4,
            horizon_seconds=30,
            max_gap_seconds=10,
            max_staleness_seconds=10,
            hazards=("fire",),
        )


def test_training_rejects_nonpositive_torch_threads(tmp_path):
    from aerosentinel.intelligence.train_risk import train_from_unreal

    with pytest.raises(ValueError, match="torch_threads must be positive"):
        train_from_unreal(
            data=tmp_path,
            output=tmp_path / "risk.pt",
            torch_threads=0,
        )


def test_training_writes_loadable_checkpoint_when_torch_is_available(tmp_path):
    pytest.importorskip("torch")
    from aerosentinel.intelligence.risk_lstm import load_predictor
    from aerosentinel.intelligence.train_risk import train_from_unreal

    for run_id, seed in (("run-a", 7), ("run-b", 8)):
        for seconds in range(0, 301, 5):
            phase = "Developing" if seconds >= 120 else "Idle"
            _write_sensor(tmp_path, seconds, run_id=run_id, seed=seed, phase=phase)
        _write_timeline(tmp_path, run_id=run_id, seed=seed)

    checkpoint = tmp_path / "risk.pt"
    result = train_from_unreal(
        data=tmp_path,
        output=checkpoint,
        window_steps=4,
        horizon_seconds=30,
        max_gap_seconds=10,
        max_staleness_seconds=10,
        hazards=("flood",),
        epochs=2,
        batch_size=8,
        hidden_size=4,
        layers=1,
        seed=3,
    )

    predictor = load_predictor(checkpoint)
    sample_window = build_training_windows(
        load_unreal_dataset(tmp_path),
        window_steps=4,
        horizon_seconds=30,
        max_gap_seconds=10,
        max_staleness_seconds=10,
    ).features[0]
    probabilities = predictor.predict_proba(sample_window)
    assert checkpoint.is_file()
    assert Path(result["metrics"]).is_file()
    assert result["metadata"]["torch_threads"] == 1
    assert set(probabilities) == {"flood"}
    assert 0.0 <= probabilities["flood"] <= 1.0


def test_loader_reports_invalid_sensor_json(tmp_path):
    directory = tmp_path / "Rainfall" / "DRN-001" / "run-a"
    directory.mkdir(parents=True)
    (directory / "broken.json").write_text("{", encoding="utf-8")

    with pytest.raises(UnrealDatasetError, match="broken.json"):
        load_unreal_dataset(tmp_path)


def test_window_summaries_keep_level_range_change_and_latest_availability():
    from aerosentinel.intelligence.risk_xgboost import summarize_windows, summary_names

    window = np.zeros((1, 3, len(INPUT_NAMES)), dtype=np.float32)
    window[0, :, 0] = [1.0, 5.0, 3.0]
    window[0, -1, len(FEATURE_NAMES)] = 1.0
    summary = dict(zip(summary_names(), summarize_windows(window)[0], strict=True))

    rain = FEATURE_NAMES[0]
    assert [summary[f"{rain}_{kind}"] for kind in ("last", "mean", "minimum", "maximum", "change")] == [3, 3, 1, 5, 2]
    assert summary[f"{rain}_available"] == 1.0


def test_xgboost_training_writes_a_loadable_model(tmp_path):
    pytest.importorskip("xgboost")
    from aerosentinel.intelligence.risk_xgboost import load_xgboost_predictor, train_xgboost_from_unreal

    for run_id, seed in (("run-a", 7), ("run-b", 8)):
        for seconds in range(0, 301, 5):
            _write_sensor(tmp_path, seconds, run_id=run_id, seed=seed, phase="Developing" if seconds >= 120 else "Idle")
        _write_timeline(tmp_path, run_id=run_id, seed=seed)
    settings = {"window_steps": 4, "horizon_seconds": 30, "max_gap_seconds": 10, "max_staleness_seconds": 10}
    result = train_xgboost_from_unreal(
        data=tmp_path, output=tmp_path / "risk.json", hazards=("flood",), rounds=5, **settings
    )

    window = build_training_windows(load_unreal_dataset(tmp_path), **settings).features[0]
    probabilities = load_xgboost_predictor(result["artifact"]).predict_proba(window)
    assert set(probabilities) == {"flood"} and 0.0 <= probabilities["flood"] <= 1.0
    assert Path(result["metrics"]).is_file()


def test_earthquakes_are_accepted_but_not_forecast_and_unknown_types_are_rejected(tmp_path):
    _write_sensor(tmp_path, 10, phase="Developing")
    _write_timeline(tmp_path)
    paths = [next(tmp_path.rglob("rainfall_*.json")), next(tmp_path.rglob("disaster_timeline.jsonl"))]
    originals = [path.read_text(encoding="utf-8") for path in paths]
    for path, text in zip(paths, originals, strict=True):
        path.write_text(text.replace('"Flood"', '"Earthquake"'), encoding="utf-8")

    dataset = load_unreal_dataset(tmp_path)
    assert dataset.records[0].active_hazards == frozenset()
    assert not dataset.timeline

    for path, text in zip(paths, originals, strict=True):
        path.write_text(text.replace('"Flood"', '"Meteor"'), encoding="utf-8")
        with pytest.raises(UnrealDatasetError):
            load_unreal_dataset(tmp_path)
        path.write_text(text, encoding="utf-8")


def test_a_stronger_overlapping_hazard_does_not_hide_an_active_one(tmp_path):
    _write_sensor(tmp_path, 10)
    path = next(tmp_path.rglob("rainfall_*.json"))
    record = json.loads(path.read_text(encoding="utf-8"))
    record["ground_truth"] = {
        "disaster_type": "Earthquake", "disaster_phase": "Peak",
        "instances": [{"disaster_type": "Earthquake", "disaster_phase": "Peak"},
                      {"disaster_type": "ForestFire", "disaster_phase": "Developing"}],
    }
    path.write_text(json.dumps(record), encoding="utf-8")

    assert load_unreal_dataset(tmp_path).records[0].active_hazards == {"fire"}


def test_scenario_split_holds_out_examples_of_a_rare_hazard():
    from aerosentinel.intelligence.unreal_dataset import TrainingWindows

    targets = np.zeros((60, 4), dtype=np.float32)
    targets[[0, 6], 2] = 1.0  # landslides in only two of the ten scenarios
    windows = TrainingWindows(
        features=np.zeros((60, 2, 20), dtype=np.float32), targets=targets,
        scenario_ids=tuple(f"run:{i // 6}" for i in range(60)), series_ids=("zone-a",) * 60,
        sample_times=np.arange(60.0), input_start_times=np.arange(60.0), forecast_end_times=np.arange(60.0),
    )
    for seed in range(5):
        training, validation, _ = split_training_windows(windows, seed=seed)
        assert len(validation) == 12
        assert targets[training, 2].sum() == targets[validation, 2].sum() == 1


def test_readings_outside_every_zone_are_kept(tmp_path):
    path = _write_sensor(tmp_path, 10)
    path = path if path else next((tmp_path).rglob("*.json"))
    document = json.loads(path.read_text(encoding="utf-8"))
    document["region"] = {"region_id": "None"}
    path.write_text(json.dumps(document), encoding="utf-8")

    dataset = load_unreal_dataset(tmp_path)

    assert (len(dataset.records), dataset.records_outside_zones) == (1, 1)
