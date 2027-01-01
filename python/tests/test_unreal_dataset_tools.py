"""Tests for the Unreal dataset validator and run-level YOLO builder."""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
VALIDATOR = REPO / "unreal" / "AeroSentineal 5.8 - 5" / "Simulation" / "Tools" / "validate_dataset.py"
BUILDER = REPO / "scripts" / "build_unreal_yolo_dataset.py"
RUNS = ("run-a", "run-b")
TAXONOMY_VERSION = "aero.labels/3"
SCENARIO_ENGINE_VERSION = "3"


def write_json(path: Path, value: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value), encoding="utf-8")


def make_dataset(root: Path) -> None:
    for run_id in RUNS:
        write_json(root / run_id / "manifest.json", {
            "schema_version": "aero.dataset_manifest/1",
            "scenario_engine_version": SCENARIO_ENGINE_VERSION,
            "run_id": run_id,
            "crs": {"engine_origin_latitude": 27.05, "engine_origin_longitude": 88.26},
            "label_taxonomy": {
                "version": TAXONOMY_VERSION,
                "classes": [{"index": 0, "name": "Flood"}, {"index": 1, "name": "ForestFire"}],
            },
        })
        timeline = root / "GroundTruth" / "DRN-001" / run_id / "disaster_timeline.jsonl"
        timeline.parent.mkdir(parents=True, exist_ok=True)
        timeline.write_text(json.dumps({"schema": "aero.disaster_timeline/1"}) + "\n", encoding="utf-8")


def write_gas_record(root: Path, index: int, sim_seconds: float, *, ground_truth: bool = True) -> None:
    gas = {"dropout": True}
    if ground_truth:
        gas["co2_ppm_ground_truth"] = 420.0
    write_json(root / "Gas" / "DRN-001" / RUNS[0] / f"gas_{index}.json", {
        "schema": "aero.sensor_record/1",
        "scenario_engine_version": SCENARIO_ENGINE_VERSION,
        "scenario_run_id": RUNS[0],
        "scenario_episode": 0,
        "sensor": "Gas",
        "sample_index": index,
        "sim_seconds": sim_seconds,
        "skipped_captures_total": 0,
        "label_taxonomy_version": TAXONOMY_VERSION,
        "crs": {"engine_origin_latitude": 27.05, "engine_origin_longitude": 88.26},
        "ground_truth": {"hazard_count": 0, "instances": []},
        "gas": gas,
    })


def validate(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(VALIDATOR), str(root)],
        capture_output=True,
        text=True,
        check=False,
    )


def test_validator_uses_run_level_manifest_and_timeline_layout(tmp_path):
    make_dataset(tmp_path)
    write_gas_record(tmp_path, 0, 5.0)

    result = validate(tmp_path)

    assert result.returncode == 0, result.stderr
    assert '"ok": true' in result.stdout
    assert "missing manifest" not in result.stderr


def test_validator_rejects_duplicate_sensor_instants(tmp_path):
    make_dataset(tmp_path)
    write_gas_record(tmp_path, 0, 5.0)
    write_gas_record(tmp_path, 1, 5.0)

    result = validate(tmp_path)

    assert result.returncode == 1
    assert "repeats sim_seconds" in result.stderr


def test_validator_rejects_dropout_without_sensor_ground_truth(tmp_path):
    make_dataset(tmp_path)
    write_gas_record(tmp_path, 0, 5.0, ground_truth=False)

    result = validate(tmp_path)

    assert result.returncode == 1
    assert "dropped gas sample has no sensor ground truth" in result.stderr


def test_yolo_builder_keeps_runs_disjoint_and_empty_labels(tmp_path):
    datasets = tmp_path / "Datasets"
    make_dataset(datasets)
    for run_id in RUNS:
        frame_dir = datasets / "RGB" / "DRN-001" / run_id
        for index in range(2):
            frame = frame_dir / f"rgb_{index:06d}.png"
            frame.parent.mkdir(parents=True, exist_ok=True)
            frame.write_bytes(b"png")
            frame.with_name(f"{frame.stem}_mask.png").write_bytes(b"mask")  # not a frame of its own
            frame.with_suffix(".txt").write_text(
                "" if index == 0 else "0 0.5 0.5 0.2 0.2\n",
                encoding="utf-8",
            )

    output = tmp_path / "yolo"
    result = subprocess.run(
        [sys.executable, str(BUILDER), str(datasets), str(output), "--val-fraction", "0.5"],
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 0, result.stderr
    assert "skipped 0" in result.stdout
    train_images = list((output / "images" / "train").glob("*.png"))
    val_images = list((output / "images" / "val").glob("*.png"))
    train_runs = {path.name.split("_", 1)[0] for path in train_images}
    val_runs = {path.name.split("_", 1)[0] for path in val_images}
    assert len(train_images) + len(val_images) == 4
    assert train_runs.isdisjoint(val_runs)
    assert len(list((output / "labels").rglob("*.txt"))) == 4
    assert any(not path.read_text(encoding="utf-8") for path in (output / "labels").rglob("*.txt"))
    assert "ForestFire" in (output / "dataset.yaml").read_text(encoding="utf-8")


def test_yolo_builder_rejects_mixed_scenario_engine_versions(tmp_path):
    datasets = tmp_path / "Datasets"
    make_dataset(datasets)
    for run_id in RUNS:
        frame_dir = datasets / "RGB" / "DRN-001" / run_id
        frame_dir.mkdir(parents=True, exist_ok=True)
        (frame_dir / "rgb.png").write_bytes(b"png")
        (frame_dir / "rgb.txt").write_text("", encoding="utf-8")

    manifest_path = datasets / RUNS[1] / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest["scenario_engine_version"] = "1"
    write_json(manifest_path, manifest)

    output = tmp_path / "yolo"
    result = subprocess.run(
        [sys.executable, str(BUILDER), str(datasets), str(output)],
        capture_output=True,
        text=True,
        check=False,
    )

    assert result.returncode == 2
    assert "scenario or label taxonomy differs" in result.stderr
    assert not output.exists()
