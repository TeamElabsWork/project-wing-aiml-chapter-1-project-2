#!/usr/bin/env python3
"""Build a YOLO dataset from run-scoped Unreal images and labels.

Usage: python scripts/build_unreal_yolo_dataset.py <Simulation/Datasets> <out_dir>
       [--sensor RGB|Thermal] [--val-fraction 0.2] [--train-empty-share 0.25]

Entire scenario runs are assigned to one split so adjacent frames cannot leak between
training and validation. Empty label files are retained as verified negatives.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path

import numpy as np
from aerosentinel.intelligence.unreal_dataset import balanced_holdout


def validation_runs(boxes: dict[str, list[int]], fraction: float) -> set[str]:
    """A repeatable choice of ``fraction`` of the runs, given how many boxes of each class every run has.

    At least one run stays on each side if possible, and so does every class that two runs or more show.
    """
    run_ids = sorted(boxes)
    if len(run_ids) < 2 or not 0.0 < fraction < 1.0:
        return set(run_ids[: round(len(run_ids) * fraction)])
    chosen = balanced_holdout(np.array([boxes[run] for run in run_ids], dtype=float), fraction, np.random.default_rng(42))
    return {run_ids[i] for i in chosen}


def _box_classes(frame: Path) -> list[int]:
    label = frame.with_suffix(".txt")
    return [int(line.split()[0]) for line in label.read_text(encoding="utf-8").splitlines() if line.strip()] if label.is_file() else []


def thinned(frames: list[Path], empty_share: float) -> list[Path]:
    """All frames with a hazard, plus evenly spread empty ones up to ``empty_share`` of the result."""
    empty = [frame for frame in frames if not _box_classes(frame)]
    wanted = round((len(frames) - len(empty)) * empty_share / (1.0 - empty_share))
    if wanted >= len(empty):
        return frames
    hidden = set(empty)
    kept = {empty[i * len(empty) // wanted] for i in range(wanted)}
    return [frame for frame in frames if frame in kept or frame not in hidden]


def clear_previous_build(out_dir: Path) -> None:
    """Remove an earlier build, so no run stays behind in the split it has since left."""
    if not out_dir.exists() or not any(out_dir.iterdir()):
        return
    marker = out_dir / "dataset.yaml"
    if not marker.is_file() or not marker.read_text(encoding="utf-8").startswith("# scenario_engine_version:"):
        raise ValueError(f"output directory holds files this script did not make: {out_dir}")
    for name in ("images", "labels"):
        shutil.rmtree(out_dir / name, ignore_errors=True)


def read_taxonomy(manifest_path: Path, run_id: str) -> tuple[str, str, list[str]]:
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8-sig"))
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        raise ValueError(f"{manifest_path}: unable to read run manifest: {exc}") from exc

    if not isinstance(manifest, dict) or manifest.get("run_id") != run_id:
        raise ValueError(f"{manifest_path}: manifest run_id does not match {run_id!r}")
    engine_version = manifest.get("scenario_engine_version", "legacy")
    if not isinstance(engine_version, str) or not engine_version:
        raise ValueError(f"{manifest_path}: invalid scenario_engine_version")
    taxonomy = manifest.get("label_taxonomy")
    if not isinstance(taxonomy, dict) or not isinstance(taxonomy.get("classes"), list):
        raise ValueError(f"{manifest_path}: missing label_taxonomy.classes")

    indexed: dict[int, str] = {}
    for entry in taxonomy["classes"]:
        if not isinstance(entry, dict):
            raise ValueError(f"{manifest_path}: invalid label taxonomy entry")
        index, name = entry.get("index"), entry.get("name")
        if isinstance(index, bool) or not isinstance(index, int) or not isinstance(name, str) or not name:
            raise ValueError(f"{manifest_path}: invalid label taxonomy index or name")
        if index in indexed:
            raise ValueError(f"{manifest_path}: duplicate label class index {index}")
        indexed[index] = name

    if sorted(indexed) != list(range(len(indexed))):
        raise ValueError(f"{manifest_path}: label class indices must be contiguous from zero")
    version = taxonomy.get("version")
    if not isinstance(version, str) or not version:
        raise ValueError(f"{manifest_path}: missing label_taxonomy.version")
    return engine_version, version, [indexed[index] for index in range(len(indexed))]


def build_dataset(
    datasets: Path, out_dir: Path, sensor: str, val_fraction: float, train_empty_share: float | None = None
) -> dict[str, int]:
    datasets = datasets.resolve()
    out_dir = out_dir.resolve()
    if not datasets.is_dir():
        raise ValueError(f"dataset directory does not exist: {datasets}")
    if out_dir == datasets or datasets in out_dir.parents:
        raise ValueError("output directory must be outside the source dataset")

    sensor_root = datasets / sensor
    if not sensor_root.is_dir():
        raise ValueError(f"sensor directory does not exist: {sensor_root}")

    counts = {"train": 0, "val": 0, "skipped": 0}
    split_runs: dict[str, set[str]] = {"train": set(), "val": set()}
    scenario_engine_version: str | None = None
    taxonomy_version: str | None = None
    classes: list[str] | None = None
    run_inputs: list[tuple[Path, list[Path]]] = []

    for drone_dir in sorted(path for path in sensor_root.iterdir() if path.is_dir()):
        for run_dir in sorted(path for path in drone_dir.iterdir() if path.is_dir()):
            frames = sorted(path for path in run_dir.glob("*.png") if not path.stem.endswith(("_radiometric", "_mask")))
            if not frames:
                continue

            manifest_path = datasets / run_dir.name / "manifest.json"
            run_engine_version, run_taxonomy_version, run_classes = read_taxonomy(manifest_path, run_dir.name)
            if scenario_engine_version is None:
                scenario_engine_version = run_engine_version
                taxonomy_version, classes = run_taxonomy_version, run_classes
            elif (run_engine_version, run_taxonomy_version, run_classes) != (
                scenario_engine_version,
                taxonomy_version,
                classes,
            ):
                raise ValueError(f"{manifest_path}: scenario or label taxonomy differs from other runs")

            run_inputs.append((run_dir, frames))

    if scenario_engine_version is None or taxonomy_version is None or classes is None:
        raise ValueError(f"no labelled {sensor} frames found under {sensor_root}")
    clear_previous_build(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    names = "\n".join(f"  {index}: {json.dumps(name)}" for index, name in enumerate(classes))
    yaml = (
        f"# scenario_engine_version: {json.dumps(scenario_engine_version)}\n"
        f"# label_taxonomy_version: {json.dumps(taxonomy_version)}\n"
        f"path: {json.dumps(out_dir.as_posix())}\n"
        "train: images/train\n"
        "val: images/val\n"
        f"names:\n{names}\n"
    )
    (out_dir / "dataset.yaml").write_text(yaml, encoding="utf-8")

    boxes = {run_dir.name: [1] + [0] * len(classes) for run_dir, _ in run_inputs}
    for run_dir, frames in run_inputs:
        for index in (index for frame in frames for index in _box_classes(frame)):
            boxes[run_dir.name][1 + index] += 1
    chosen = validation_runs(boxes, val_fraction)
    training = [frame for run_dir, frames in run_inputs if run_dir.name not in chosen for frame in frames]
    used = set(training if train_empty_share is None else thinned(training, train_empty_share))
    for run_dir, frames in run_inputs:
        split = "val" if run_dir.name in chosen else "train"
        if split == "train":
            frames = [frame for frame in frames if frame in used]
        for frame in frames:
            label = frame.with_suffix(".txt")
            if not label.is_file():
                counts["skipped"] += 1
                continue

            split_runs[split].add(run_dir.name)
            relative = frame.relative_to(datasets).as_posix()
            suffix = hashlib.sha256(relative.encode("utf-8")).hexdigest()[:12]
            output_name = f"{run_dir.name[:8]}_{suffix}_{frame.name}"
            image_dir = out_dir / "images" / split
            label_dir = out_dir / "labels" / split
            image_dir.mkdir(parents=True, exist_ok=True)
            label_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(frame, image_dir / output_name)
            shutil.copy2(label, label_dir / f"{Path(output_name).stem}.txt")
            counts[split] += 1

    if counts["train"] + counts["val"] == 0:
        raise ValueError(f"no labelled {sensor} frames found under {sensor_root}")

    print(
        f"train {counts['train']} frames / {len(split_runs['train'])} runs, "
        f"val {counts['val']} frames / {len(split_runs['val'])} runs, "
        f"skipped {counts['skipped']}"
    )
    if counts["train"] == 0 or counts["val"] == 0:
        print("warning: one split is empty; capture more scenario runs before training", file=sys.stderr)
    return counts


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("datasets", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--sensor", choices=("RGB", "Thermal"), default="RGB")
    parser.add_argument("--val-fraction", type=float, default=0.2)
    parser.add_argument("--train-empty-share", type=float,
                        help="keep only enough frames without a hazard to make up this share of the training "
                             "frames; the validation frames are never thinned")
    args = parser.parse_args()
    if args.train_empty_share is not None and not 0.0 <= args.train_empty_share < 1.0:
        parser.error("--train-empty-share must be at least 0 and below 1")
    if not 0.0 <= args.val_fraction <= 1.0:
        parser.error("--val-fraction must be between 0 and 1")
    try:
        build_dataset(args.datasets, args.out, args.sensor, args.val_fraction, args.train_empty_share)
    except ValueError as exc:
        parser.error(str(exc))
    return 0


if __name__ == "__main__":
    sys.exit(main())
