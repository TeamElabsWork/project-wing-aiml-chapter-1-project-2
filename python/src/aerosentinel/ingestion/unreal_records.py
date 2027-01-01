"""Decode native Unreal captures without exposing evaluation ground truth."""
from __future__ import annotations

import hashlib
import math
import re
from pathlib import Path
from typing import Any

SENSORS = {
    "rgb": ("rgb", "camera"),
    "thermal": ("thermal", "thermal"),
    "waterlevel": ("water_level", "water_level"),
    "rainfall": ("rainfall", "rainfall"),
    "soilmoisture": ("soil_moisture", "soil_moisture"),
    "weather": ("weather", "weather"),
    "gas": ("gas", "gas"),
    "seismic": ("seismic", "seismic"),
    "telemetry": ("telemetry", "telemetry"),
}
MAX_IMAGE_SIZE_BYTES = 10 * 1024 * 1024


def frame_path(record: dict[str, Any], record_path: Path) -> Path | None:
    frame_file = record.get("frame_file")
    if not isinstance(frame_file, str) or not frame_file:
        return None
    image_path = (record_path.parent / frame_file).resolve()
    if record_path.parent.resolve() not in image_path.parents:
        raise ValueError(f"{record_path}: frame_file must stay within the sensor directory")
    return image_path


def _readings(block: Any, sensor: str) -> dict[str, float]:
    if not isinstance(block, dict):
        return {}
    readings: dict[str, float] = {}
    for key, raw_value in block.items():
        if not isinstance(raw_value, (int, float)) or isinstance(raw_value, bool):
            continue
        value = float(raw_value)
        if not math.isfinite(value):
            continue
        if key.endswith("_measured"):
            name = key.removesuffix("_measured")
            if name.endswith("_cm"):
                name = name.removesuffix("_cm") + "_m"
                value /= 100.0
            readings[name] = value
        elif sensor == "telemetry":
            readings[key] = value
    return readings


def observation_from_record(
    record: dict[str, Any],
    record_path: Path,
    *,
    region_id: str = "region-001",
) -> dict[str, Any]:
    if record.get("schema") != "aero.sensor_record/1":
        raise ValueError(f"{record_path}: unsupported or missing Unreal sensor schema")
    sensor_name = re.sub(r"[^a-z]", "", str(record.get("sensor", "")).lower())
    sensor_info = SENSORS.get(sensor_name)
    if sensor_info is None:
        raise ValueError(f"{record_path}: unsupported sensor {record.get('sensor')!r}")
    sensor_type, block_name = sensor_info

    pose = record.get("pose")
    wgs84 = pose.get("wgs84") if isinstance(pose, dict) else None
    if not isinstance(wgs84, dict):
        raise ValueError(f"{record_path}: missing pose.wgs84")
    region = record.get("region")
    zone_name = region.get("region_id") if isinstance(region, dict) else None
    zone_slug = re.sub(r"[^a-z0-9]+", "-", str(zone_name or "unassigned").lower()).strip("-")
    run_id = str(record.get("scenario_run_id") or "unscoped")
    sample_index = record.get("sample_index")
    if not isinstance(sample_index, int) or isinstance(sample_index, bool) or sample_index < 0:
        raise ValueError(f"{record_path}: sample_index must be a non-negative integer")
    timestamp = record.get("utc_iso")
    if not isinstance(timestamp, str) or not timestamp:
        raise ValueError(f"{record_path}: missing utc_iso timestamp")
    sensor_block = record.get(block_name)

    # Drones of one run number their samples alike. The first drone keeps the IDs it had when it was the only one.
    drone = str(record.get("drone_id") or "DRN-001")
    source = sensor_name if drone == "DRN-001" else f"{drone}|{sensor_name}"
    digest = hashlib.sha256(f"{run_id}|{source}|{sample_index}".encode()).hexdigest()[:20]
    image_path = frame_path(record, record_path)
    image_uri = image_path.as_uri() if image_path is not None else None

    return {
        "id": f"obs-{digest}",
        "region_id": region_id,
        "zone_id": f"{region_id}/z-{zone_slug}",
        "patrol_id": f"patrol-{run_id}",
        "sensor": sensor_type,
        "timestamp": timestamp,
        "position": {
            "lat": wgs84.get("latitude"),
            "lon": wgs84.get("longitude"),
            "alt_m": wgs84.get("altitude_m", 0.0),
        },
        "image_uri": image_uri,
        "readings": _readings(sensor_block, sensor_name),
    }
