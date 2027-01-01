"""Load Unreal Engine sensor exports and build leakage-aware risk-training windows."""
from __future__ import annotations

import json
import math
from bisect import bisect_left, bisect_right
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any

import numpy as np

FEATURE_NAMES = (
    "rainfall_mm_per_hour",
    "soil_moisture_fraction",
    "water_depth_m",
    "air_temperature_c",
    "wind_speed_mps",
    "visibility_m",
    "pm25_ug_per_m3",
    "co2_ppm",
    "position_x_km",
    "position_y_km",
)
INPUT_NAMES = FEATURE_NAMES + tuple(f"{name}_available" for name in FEATURE_NAMES)
OUTSIDE_ZONES = "z-none"
HAZARD_NAMES = ("flood", "fire", "landslide", "structural_crack")

_SENSOR_DIRS = ("Rainfall", "SoilMoisture", "WaterLevel", "Weather", "Gas", "Thermal")
_ACTIVE_PHASES = frozenset({"Triggered", "Developing", "Peak", "Receding"})
_DISASTER_TO_HAZARD = {
    "Flood": "flood",
    "ForestFire": "fire",
    "Landslide": "landslide",
    "StructuralDamage": "structural_crack",
}
# Unreal also simulates these. They are valid records, but no risk model forecasts them.
_KNOWN_DISASTERS = {"None", "Earthquake", "StormDamage", "Avalanche", *_DISASTER_TO_HAZARD}


class UnrealDatasetError(ValueError):
    """Raised when an Unreal export is malformed or cannot form training examples."""


@dataclass(frozen=True)
class UnrealRecord:
    scenario_id: str
    region_id: str
    sim_seconds: float
    features: tuple[float | None, ...]
    active_hazards: frozenset[str]
    drone_id: str = ""


@dataclass(frozen=True)
class TimelineEvent:
    scenario_id: str
    sim_seconds: float
    hazard: str
    active: bool
    x_km: float
    y_km: float
    radius_km: float


@dataclass(frozen=True)
class UnrealDataset:
    records: tuple[UnrealRecord, ...]
    timeline: tuple[TimelineEvent, ...]
    sensor_files_read: int
    timeline_files_read: int
    records_outside_zones: int


@dataclass(frozen=True)
class TrainingWindows:
    features: np.ndarray
    targets: np.ndarray
    scenario_ids: tuple[str, ...]
    series_ids: tuple[str, ...]
    sample_times: np.ndarray
    input_start_times: np.ndarray
    forecast_end_times: np.ndarray


def _number(value: Any, *, path: Path, field: str) -> float:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise UnrealDatasetError(f"{path}: {field} must be a number")
    result = float(value)
    if not math.isfinite(result):
        raise UnrealDatasetError(f"{path}: {field} must be finite")
    return result


def _scenario_id(run_id: str, seed: int | None) -> str:
    return f"{run_id}:{seed if seed is not None else 'unseeded'}"


def _run_id(document: dict[str, Any], path: Path, root: Path) -> str:
    explicit = document.get("scenario_run_id")
    if explicit:
        if not isinstance(explicit, str):
            raise UnrealDatasetError(f"{path}: scenario_run_id must be a string")
        return explicit
    relative_parent = path.parent.relative_to(root)
    if relative_parent.parts and relative_parent.parts[-1] not in {"DRN-001", "GroundTruth"}:
        return relative_parent.parts[-1]
    return "legacy"


def _seed(document: dict[str, Any], path: Path) -> int | None:
    value = document.get("scenario_seed")
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, int):
        raise UnrealDatasetError(f"{path}: scenario_seed must be an integer")
    return value


def _sensor_features(sensor: str, document: dict[str, Any], path: Path) -> dict[str, float]:
    block_name, fields = {
        "Rainfall": ("rainfall", {"rainfall_mm_per_hour_measured": "rainfall_mm_per_hour"}),
        "SoilMoisture": ("soil_moisture", {"soil_moisture_fraction_measured": "soil_moisture_fraction"}),
        "WaterLevel": ("water_level", {"water_depth_cm_measured": "water_depth_m"}),
        "Weather": ("weather", {
            "precipitation_mm_per_hour_measured": "rainfall_mm_per_hour",
            "air_temperature_c_measured": "air_temperature_c",
            "wind_speed_mps_measured": "wind_speed_mps",
            "visibility_m_measured": "visibility_m",
        }),
        "Gas": ("gas", {
            "pm25_ug_per_m3_measured": "pm25_ug_per_m3",
            "co2_ppm_measured": "co2_ppm",
        }),
        "Thermal": ("thermal", {"ambient_air_c_measured": "air_temperature_c"}),
    }[sensor]
    block = document.get(block_name)
    if not isinstance(block, dict):
        raise UnrealDatasetError(f"{path}: missing {block_name!r} sensor block")

    values: dict[str, float] = {}
    for source, target in fields.items():
        if source not in block:
            continue
        value = _number(block[source], path=path, field=f"{block_name}.{source}")
        values[target] = value / 100.0 if target == "water_depth_m" else value
    return values


def _parse_sensor_file(path: Path, root: Path) -> tuple[UnrealRecord, int | None, str]:
    try:
        document = json.loads(path.read_text(encoding="utf-8-sig"))
    except (OSError, UnicodeError, json.JSONDecodeError) as exc:
        raise UnrealDatasetError(f"{path}: unable to read sensor JSON: {exc}") from exc
    if not isinstance(document, dict) or document.get("schema") != "aero.sensor_record/1":
        raise UnrealDatasetError(f"{path}: expected schema 'aero.sensor_record/1'")

    sensor = document.get("sensor")
    if sensor not in _SENSOR_DIRS:
        raise UnrealDatasetError(f"{path}: unsupported sensor name {sensor!r}")
    sim_seconds = _number(document.get("sim_seconds"), path=path, field="sim_seconds")
    if sim_seconds < 0:
        raise UnrealDatasetError(f"{path}: sim_seconds must not be negative")

    region = document.get("region")
    region_id = region.get("region_id") if isinstance(region, dict) else None
    run_id = _run_id(document, path, root)
    seed = _seed(document, path)
    if not isinstance(region_id, str) or not region_id or region_id == "None":
        region_id = OUTSIDE_ZONES  # hazards happen there too, and the zone is not an input of the model

    ground_truth = document.get("ground_truth", {})
    if not isinstance(ground_truth, dict):
        raise UnrealDatasetError(f"{path}: ground_truth must be an object")
    disaster = ground_truth.get("disaster_type", "None")
    phase = ground_truth.get("disaster_phase", "Idle")
    if not isinstance(disaster, str) or not isinstance(phase, str):
        raise UnrealDatasetError(f"{path}: ground-truth disaster type and phase must be strings")
    if disaster not in _KNOWN_DISASTERS:
        raise UnrealDatasetError(f"{path}: unsupported disaster_type {disaster!r}")
    # The top-level fields hold only the strongest hazard here; "instances" lists every overlapping one.
    instances = ground_truth.get("instances") or [ground_truth]
    if not isinstance(instances, list) or not all(isinstance(item, dict) for item in instances):
        raise UnrealDatasetError(f"{path}: ground_truth.instances must be a list of objects")
    active_hazards = frozenset(
        _DISASTER_TO_HAZARD[item["disaster_type"]]
        for item in instances
        if item.get("disaster_type") in _DISASTER_TO_HAZARD and item.get("disaster_phase") in _ACTIVE_PHASES
    )

    feature_values: dict[str, float | None] = {name: None for name in FEATURE_NAMES}
    for name, value in _sensor_features(sensor, document, path).items():
        feature_values[name] = value

    pose = document.get("pose", {})
    engine_location = pose.get("engine_location_cm", {}) if isinstance(pose, dict) else {}
    if isinstance(engine_location, dict):
        for field, feature in (("x", "position_x_km"), ("y", "position_y_km")):
            if field in engine_location:
                feature_values[feature] = _number(
                    engine_location[field], path=path, field=f"pose.engine_location_cm.{field}"
                ) / 100_000.0

    return UnrealRecord(
        scenario_id=_scenario_id(run_id, seed),
        region_id=region_id,
        sim_seconds=sim_seconds,
        features=tuple(feature_values[name] for name in FEATURE_NAMES),
        active_hazards=active_hazards,
        drone_id=str(document.get("drone_id") or ""),
    ), seed, run_id


def _parse_timeline_file(path: Path, root: Path) -> list[tuple[TimelineEvent, int | None, str]]:
    try:
        lines = path.read_text(encoding="utf-8-sig").splitlines()
    except (OSError, UnicodeError) as exc:
        raise UnrealDatasetError(f"{path}: unable to read disaster timeline: {exc}") from exc
    parsed: list[tuple[TimelineEvent, int | None, str]] = []
    for line_number, line in enumerate(lines, start=1):
        if not line.strip():
            continue
        try:
            document = json.loads(line)
        except json.JSONDecodeError as exc:
            raise UnrealDatasetError(f"{path}:{line_number}: invalid JSON: {exc}") from exc
        if not isinstance(document, dict) or document.get("schema") != "aero.disaster_timeline/1":
            raise UnrealDatasetError(f"{path}:{line_number}: expected schema 'aero.disaster_timeline/1'")

        sim_seconds = _number(document.get("sim_seconds"), path=path, field=f"line {line_number}.sim_seconds")
        disaster = document.get("disaster_type")
        phase = document.get("disaster_phase")
        if disaster not in _KNOWN_DISASTERS or not isinstance(phase, str):
            raise UnrealDatasetError(f"{path}:{line_number}: invalid disaster type or phase")
        origin = document.get("origin_cm")
        if not isinstance(origin, dict):
            raise UnrealDatasetError(f"{path}:{line_number}: origin_cm must be an object")
        x_km = _number(origin.get("x"), path=path, field=f"line {line_number}.origin_cm.x") / 100_000.0
        y_km = _number(origin.get("y"), path=path, field=f"line {line_number}.origin_cm.y") / 100_000.0
        radius_km = _number(
            document.get("affected_radius_cm"), path=path, field=f"line {line_number}.affected_radius_cm"
        ) / 100_000.0
        if radius_km < 0:
            raise UnrealDatasetError(f"{path}:{line_number}: affected_radius_cm must not be negative")
        run_id = _run_id(document, path, root)
        seed = _seed(document, path)
        hazard = _DISASTER_TO_HAZARD.get(disaster)
        if hazard:
            parsed.append((
                TimelineEvent(
                    scenario_id=_scenario_id(run_id, seed),
                    sim_seconds=sim_seconds,
                    hazard=hazard,
                    active=phase in _ACTIVE_PHASES,
                    x_km=x_km,
                    y_km=y_km,
                    radius_km=radius_km,
                ),
                seed,
                run_id,
            ))
    return parsed


def load_unreal_dataset(root: str | Path) -> UnrealDataset:
    """Read scalar Unreal sensor records and disaster timelines under a dataset root.

    Only measured sensor values are used as model inputs; ground-truth values are labels only.
    """
    dataset_root = Path(root)
    if not dataset_root.is_dir():
        raise UnrealDatasetError(f"Unreal dataset directory does not exist: {dataset_root}")

    sensor_paths = sorted(
        path for sensor in _SENSOR_DIRS
        for path in (dataset_root / sensor).rglob("*.json")
        if path.is_file()
    )
    timeline_paths = sorted((dataset_root / "GroundTruth").rglob("*.jsonl")) if (
        dataset_root / "GroundTruth"
    ).is_dir() else []
    if not sensor_paths:
        raise UnrealDatasetError(
            f"No Unreal scalar sensor JSON records found under {dataset_root}. "
            "Run the Unreal simulation with sensor disk recording enabled first."
        )

    parsed_timelines = [
        item for path in timeline_paths for item in _parse_timeline_file(path, dataset_root)
    ]
    timeline_seeds: dict[str, set[int]] = {}
    timeline_max_times: dict[str, float] = {}
    for _, seed, run_id in parsed_timelines:
        if seed is not None:
            timeline_seeds.setdefault(run_id, set()).add(seed)
    for event, _, run_id in parsed_timelines:
        timeline_max_times[run_id] = max(
            timeline_max_times.get(run_id, -math.inf),
            event.sim_seconds,
        )

    pending_records: list[tuple[UnrealRecord, int | None, str, Path]] = []
    outside_zones = 0
    # Nearly all of the time goes on Windows opening tens of thousands of small files, so open many at once.
    with ThreadPoolExecutor(max_workers=16) as pool:
        parsed_records = list(pool.map(lambda path: _parse_sensor_file(path, dataset_root), sensor_paths, chunksize=64))
    for path, (record, seed, run_id) in zip(sensor_paths, parsed_records, strict=True):
        outside_zones += record.region_id == OUTSIDE_ZONES
        pending_records.append((record, seed, run_id, path))

    max_sensor_times: dict[str, float] = {}
    for record, _, run_id, _ in pending_records:
        max_sensor_times[run_id] = max(max_sensor_times.get(run_id, -math.inf), record.sim_seconds)

    records: list[UnrealRecord] = []
    for record, seed, run_id, path in pending_records:
        has_matching_timeline = (
            run_id in timeline_max_times
            and max_sensor_times[run_id] <= timeline_max_times[run_id] + 30.0
        )
        if seed is None and has_matching_timeline and len(timeline_seeds.get(run_id, set())) == 1:
            inferred_seed = next(iter(timeline_seeds[run_id]))
            record = replace(record, scenario_id=_scenario_id(run_id, inferred_seed))
        elif seed is None and has_matching_timeline and len(timeline_seeds.get(run_id, set())) > 1:
            raise UnrealDatasetError(
                f"{path}: sensor records lack scenario_seed but their timeline contains multiple seeds"
            )
        records.append(record)

    timeline = tuple(event for event, _, _ in parsed_timelines)
    if not records:
        raise UnrealDatasetError(f"No sensor records found under {dataset_root}")
    return UnrealDataset(
        records=tuple(records),
        timeline=timeline,
        sensor_files_read=len(sensor_paths),
        timeline_files_read=len(timeline_paths),
        records_outside_zones=outside_zones,
    )


def _aggregate_records(records: tuple[UnrealRecord, ...]) -> dict[str, dict[str, list[tuple[float, list[float | None], set[str]]]]]:
    """Rows of simultaneous readings, by scenario and then by series: one drone in one region."""
    accumulators: dict[tuple[str, str, float], dict[str, Any]] = {}
    for record in records:
        # Drones that fly together read different places at the same time, which must not be averaged.
        series = f"{record.drone_id}/{record.region_id}" if record.drone_id else record.region_id
        key = (record.scenario_id, series, round(record.sim_seconds, 3))
        entry = accumulators.setdefault(key, {
            "values": [[] for _ in FEATURE_NAMES],
            "hazards": set(),
        })
        for index, value in enumerate(record.features):
            if value is not None:
                entry["values"][index].append(value)
        entry["hazards"].update(record.active_hazards)

    grouped: dict[str, dict[str, list[tuple[float, list[float | None], set[str]]]]] = {}
    for (scenario_id, region_id, seconds), entry in accumulators.items():
        features = [
            (sum(values) / len(values)) if values else None
            for values in entry["values"]
        ]
        grouped.setdefault(scenario_id, {}).setdefault(region_id, []).append(
            (seconds, features, entry["hazards"])
        )
    for regions in grouped.values():
        for rows in regions.values():
            rows.sort(key=lambda row: row[0])
    return grouped


def _timeline_index(events: tuple[TimelineEvent, ...]) -> dict[str, tuple[list[float], list[TimelineEvent]]]:
    indexed: dict[str, list[TimelineEvent]] = {}
    for event in events:
        indexed.setdefault(event.scenario_id, []).append(event)
    return {
        scenario_id: (
            sorted({event.sim_seconds for event in rows}),
            sorted(rows, key=lambda event: event.sim_seconds),
        )
        for scenario_id, rows in indexed.items()
    }


def _timeline_covers(times: list[float], start: float, end: float, max_gap_seconds: float) -> bool:
    first = bisect_right(times, start)
    last = bisect_right(times, end + max_gap_seconds)
    future = times[first:last]
    if not future or future[-1] < end - max_gap_seconds:
        return False
    points = [start, *future]
    return all(b - a <= max_gap_seconds for a, b in zip(points, points[1:]))


class FeatureHistory:
    """Causal feature imputation shared by training and inference."""

    def __init__(self, max_staleness_seconds: float) -> None:
        self.max_staleness_seconds = max_staleness_seconds
        self.last_values: list[float | None] = [None] * len(FEATURE_NAMES)
        self.last_seen: list[float | None] = [None] * len(FEATURE_NAMES)

    def row(self, seconds: float, values: list[float | None]) -> np.ndarray:
        current = np.zeros(len(INPUT_NAMES), dtype=np.float32)
        for index, value in enumerate(values):
            if value is not None:
                self.last_values[index], self.last_seen[index] = value, seconds
            seen = self.last_seen[index]
            if seen is not None and seconds - seen <= self.max_staleness_seconds:
                current[index] = float(self.last_values[index] or 0.0)
                current[len(FEATURE_NAMES) + index] = 1.0
        return current


def build_training_windows(
    dataset: UnrealDataset,
    *,
    window_steps: int = 12,
    horizon_seconds: float = 300.0,
    max_gap_seconds: float = 30.0,
    max_staleness_seconds: float = 15.0,
) -> TrainingWindows:
    """Create multi-hazard windows; samples without a fully observed forecast horizon are excluded."""
    if window_steps < 2:
        raise ValueError("window_steps must be at least 2")
    if horizon_seconds <= 0 or max_gap_seconds <= 0 or max_staleness_seconds < 0:
        raise ValueError("horizon_seconds and max_gap_seconds must be positive; max_staleness_seconds non-negative")

    grouped = _aggregate_records(dataset.records)
    timelines = _timeline_index(dataset.timeline)
    feature_windows: list[np.ndarray] = []
    targets: list[np.ndarray] = []
    scenarios: list[str] = []
    series_ids: list[str] = []
    sample_times: list[float] = []
    input_starts: list[float] = []
    forecast_ends: list[float] = []

    for scenario_id, regions in grouped.items():
        scenario_timeline = timelines.get(scenario_id)
        timeline_times, timeline_events = scenario_timeline if scenario_timeline else ([], [])
        timeline_max = timeline_times[-1] if timeline_times else -math.inf
        event_times = [event.sim_seconds for event in timeline_events]
        for region_id, rows in regions.items():
            times = [row[0] for row in rows]
            history = FeatureHistory(max_staleness_seconds)
            imputed_rows = [history.row(seconds, values) for seconds, values, _ in rows]

            for end_index in range(window_steps - 1, len(rows)):
                input_start_index = end_index - window_steps + 1
                current_time, _, current_hazards = rows[end_index]
                if current_hazards:
                    continue
                sequence_times = times[input_start_index:end_index + 1]
                if any(b - a > max_gap_seconds for a, b in zip(sequence_times, sequence_times[1:])):
                    continue

                forecast_end = current_time + horizon_seconds
                future_index = bisect_left(times, forecast_end - max_gap_seconds, lo=end_index + 1)
                future_rows = rows[end_index + 1:bisect_right(times, forecast_end)]

                labels = set().union(*(row[2] for row in future_rows)) if future_rows else set()
                timeline_is_complete = bool(
                    scenario_timeline
                    and timeline_max >= forecast_end - max_gap_seconds
                    and _timeline_covers(timeline_times, current_time, forecast_end, max_gap_seconds)
                )
                if timeline_is_complete:
                    start_event = bisect_right(event_times, current_time)
                    end_event = bisect_right(event_times, forecast_end)
                    position_x = rows[end_index][1][FEATURE_NAMES.index("position_x_km")]
                    position_y = rows[end_index][1][FEATURE_NAMES.index("position_y_km")]
                    for event in timeline_events[start_event:end_event]:
                        if not event.active or position_x is None or position_y is None:
                            continue
                        if math.hypot(position_x - event.x_km, position_y - event.y_km) <= event.radius_km:
                            labels.add(event.hazard)
                else:
                    if future_index >= len(rows):
                        continue
                    if times[future_index] < forecast_end - max_gap_seconds:
                        continue
                    observed_times = times[end_index:future_index + 1]
                    if any(b - a > max_gap_seconds for a, b in zip(observed_times, observed_times[1:])):
                        continue

                target = np.asarray([float(hazard in labels) for hazard in HAZARD_NAMES], dtype=np.float32)
                feature_windows.append(np.stack(imputed_rows[input_start_index:end_index + 1]))
                targets.append(target)
                scenarios.append(scenario_id)
                series_ids.append(f"{scenario_id}/{region_id}")
                sample_times.append(current_time)
                input_starts.append(times[input_start_index])
                forecast_ends.append(forecast_end)

    if not feature_windows:
        raise UnrealDatasetError(
            "No complete risk-training windows could be built. Ensure the Unreal run contains "
            "enough continuous sensor and ground-truth timeline data for the requested window/horizon."
        )
    return TrainingWindows(
        features=np.stack(feature_windows).astype(np.float32),
        targets=np.stack(targets).astype(np.float32),
        scenario_ids=tuple(scenarios),
        series_ids=tuple(series_ids),
        sample_times=np.asarray(sample_times, dtype=np.float64),
        input_start_times=np.asarray(input_starts, dtype=np.float64),
        forecast_end_times=np.asarray(forecast_ends, dtype=np.float64),
    )


def balanced_holdout(counts: np.ndarray, fraction: float, rng: np.random.Generator) -> np.ndarray:
    """Rows (scenarios) to hold out, chosen so that every column (kind of example) has about ``fraction`` of its total there.

    A purely random choice easily leaves a rare hazard on one side only.
    """
    held_out_count = max(1, min(len(counts) - 1, round(len(counts) * fraction)))
    totals = counts.sum(axis=0)
    shares = counts[:, totals > 0] / totals[totals > 0]

    def unevenness(chosen: np.ndarray) -> float:
        held_out = shares[chosen].sum(axis=0)
        one_sided = (held_out < 1e-9) | (held_out > 1.0 - 1e-9)
        return float((np.abs(held_out - fraction) + one_sided).sum())

    return min((rng.permutation(len(counts))[:held_out_count] for _ in range(500)), key=unevenness)


def split_training_windows(
    windows: TrainingWindows,
    *,
    validation_fraction: float = 0.2,
    seed: int = 42,
) -> tuple[np.ndarray, np.ndarray, str]:
    """Split by scenario seed; for one scenario, use a chronological split with a purge gap.

    Whole scenarios are held out, about ``validation_fraction`` of the windows and of each hazard's examples.
    """
    if not 0.0 < validation_fraction < 1.0:
        raise ValueError("validation_fraction must be between 0 and 1")
    scenario_ids = sorted(set(windows.scenario_ids))
    indices = np.arange(len(windows.features))
    if len(scenario_ids) > 1:
        rng = np.random.default_rng(seed)
        of_scenario = np.searchsorted(scenario_ids, windows.scenario_ids)
        counted = np.column_stack((np.ones(len(indices)), windows.targets))
        counts = np.zeros((len(scenario_ids), counted.shape[1]))
        np.add.at(counts, of_scenario, counted)
        validation_scenarios = {scenario_ids[i] for i in balanced_holdout(counts, validation_fraction, rng)}
        validation_indices = np.asarray(
            [i for i, scenario in enumerate(windows.scenario_ids) if scenario in validation_scenarios],
            dtype=np.int64,
        )
        training_indices = np.asarray(
            [i for i, scenario in enumerate(windows.scenario_ids) if scenario not in validation_scenarios],
            dtype=np.int64,
        )
        return training_indices, validation_indices, "scenario_seed"

    cutoff = float(np.quantile(windows.sample_times, 1.0 - validation_fraction))
    training_indices = indices[windows.forecast_end_times <= cutoff]
    validation_indices = indices[windows.input_start_times > cutoff]
    if len(training_indices) == 0 or len(validation_indices) == 0:
        raise UnrealDatasetError(
            "A leakage-free chronological validation split needs a longer Unreal run. "
            "Collect more simulation time or generate at least two distinct scenario seeds."
        )
    return training_indices, validation_indices, "chronological_purged"
