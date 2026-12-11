"""Join a single native flight's asynchronous sensor exports to its acknowledged timeline."""
from __future__ import annotations

import json
import math
import mimetypes
import os
from dataclasses import replace
from datetime import datetime
from pathlib import Path
from time import monotonic

from aerosentinel_schemas import GeoPoint, Observation, SensorType, utcnow
from aerosentinel_schemas.experiments import (
    ExperimentRun,
    MissionEvent,
    RecordedObservation,
    SensorConfiguration,
    SensorHealth,
    contains,
)
from aerosentinel_schemas.geo import haversine_m

from aerosentinel.geosim.world import GridZones
from aerosentinel.ingestion.unreal_records import MAX_IMAGE_SIZE_BYTES, SENSORS, frame_path, observation_from_record
from aerosentinel.intelligence.sensor_health import SensorMonitor
from aerosentinel.storage.experiments import ExperimentJournal
from aerosentinel.storage.image_store import ImageStore, ImageStoreError

DIRECTORIES = {
    SensorType.WATER_LEVEL: "WaterLevel", SensorType.SOIL_MOISTURE: "SoilMoisture",
    SensorType.WEATHER: "Weather", SensorType.RAINFALL: "Rainfall", SensorType.GAS: "Gas",
    SensorType.SEISMIC: "Seismic", SensorType.RGB: "RGB", SensorType.THERMAL: "Thermal",
    SensorType.TELEMETRY: "Telemetry",
}
# Native thermal measures ambient air. Its false-colour frame contains no calibrated surface temperature.
NATIVE_CHANNELS = {
    SensorType.THERMAL: {"ambient_air_c": (-80.0, 150.0, 30.0)},
    SensorType.TELEMETRY: {"battery_fraction": (0.0, 1.0, 1.0)},
    SensorType.GAS: {"co2_ppm": (0.0, 100000.0, 10000.0), "pm25_ug_per_m3": (0.0, 10000.0, 1000.0)},
}


class NativeTelemetry:
    def __init__(self, run: ExperimentRun, records_dir: Path, journal: ExperimentJournal,
                 images: ImageStore | None = None) -> None:
        self.run, self.journal, self.images = run, journal, images
        scenario = run.scenario
        self.zones = GridZones(scenario.region_id, scenario.bounds, scenario.zone_rows, scenario.zone_cols)
        # The airframe telemetry recorder has its own fixed one-second native cadence.
        settings = {**scenario.sensors, SensorType.TELEMETRY: SensorConfiguration(interval_s=1)}
        self.monitors = {sensor: SensorMonitor(sensor, config, channels=NATIVE_CHANNELS.get(sensor))
                         for sensor, config in settings.items()}
        root = Path(records_dir).resolve()
        self.directories = {sensor: root / DIRECTORIES[sensor] / run.plan.drone_id / run.id for sensor in settings}
        self.directory_times: dict[SensorType, int] = {}
        self.seen: dict[SensorType, set[str]] = {sensor: set() for sensor in settings}
        self.capture_seconds: dict[str, float] = {}
        self.last_sample: dict[SensorType, float] = {}
        self.visited: set[str] = set()
        self.previous_position: GeoPoint | None = None
        self.previous_altitude: float | None = None
        self.distance = 0.0
        self.next_audit = 0.0

    def zone_of(self, point: GeoPoint) -> str:
        return self.zones.zone_of(point) if contains(self.run.scenario.bounds, point) else "outside-scenario"

    def _error(self, sim_s: float, path: Path, reason: str) -> None:
        self.journal.event(MissionEvent(run_id=self.run.id, sim_s=sim_s, kind="sensor_record_error",
                                        data={"file": path.name, "reason": reason}))

    def poll(self, elapsed_s: float, *, force: bool = False) -> list[Observation]:
        """Commit eligible records at their first observed step. Caller owns the journal transaction."""
        audit = force or monotonic() >= self.next_audit
        if audit:
            self.next_audit = monotonic() + 1
        # Sensor time is double precision; the bridge episode clock is float32. Allow one
        # float32 spacing at the current magnitude before clamping to the acknowledged horizon.
        clock_tolerance = max(1e-6, math.ldexp(1, math.frexp(elapsed_s)[1] - 24))
        records = []
        for sensor, directory in self.directories.items():
            try:
                stamp = directory.stat().st_mtime_ns
                if not audit and self.directory_times.get(sensor) == stamp:
                    continue
                self.directory_times[sensor] = stamp
                with os.scandir(directory) as entries:
                    files = [Path(e.path) for e in entries if e.name not in self.seen[sensor]
                             and e.name.endswith(".json") and e.is_file(follow_symlinks=False)]
            except FileNotFoundError:
                continue
            for path in files:
                try:
                    record = json.loads(path.read_bytes())
                    if not isinstance(record, dict):
                        raise ValueError("Expected a native sensor record object")
                    if record.get("scenario_run_id") != self.run.id or record.get("drone_id") != self.run.plan.drone_id:
                        raise ValueError("Record identity differs from its run directory")
                    if record.get("sensor") != DIRECTORIES[sensor] or record.get("scenario_seed") != self.run.scenario.seed:
                        raise ValueError("Record sensor or scenario seed differs from the active run")
                    seconds = record.get("scenario_elapsed_s")
                    if (isinstance(seconds, bool) or not isinstance(seconds, (int, float))
                            or not math.isfinite(seconds) or seconds < 0):
                        raise ValueError("Missing or invalid scenario_elapsed_s")
                    seconds = round(seconds, 6)
                    if seconds <= elapsed_s + clock_tolerance:
                        records.append((min(seconds, elapsed_s), sensor, path, record))
                    else:
                        self.directory_times.pop(sensor, None)
                except (FileNotFoundError, PermissionError):
                    self.directory_times.pop(sensor, None)
                except ValueError as exc:
                    # Native JSON files are renamed into place after the write completes.
                    self._error(elapsed_s, path, str(exc))
                    self.seen[sensor].add(path.name)

        valid = []
        for seconds, sensor, path, record in sorted(records, key=lambda row: (row[0], row[1], row[2])):
            try:
                obs = self._observation(record, path)
            except (FileNotFoundError, PermissionError):
                # Frame and JSON publication can be separated by a filesystem visibility delay.
                self.directory_times.pop(sensor, None)
                continue
            except (ValueError, ImageStoreError) as exc:
                self._error(elapsed_s, path, str(exc))
                self.seen[sensor].add(path.name)
                continue
            self.seen[sensor].add(path.name)
            if obs.id in self.capture_seconds:
                continue
            self.capture_seconds[obs.id] = seconds
            self.journal.observation(RecordedObservation(run_id=self.run.id, observation=obs, arrived_at=utcnow(),
                                                         capture_sim_s=seconds, available_sim_s=elapsed_s))
            monitor = self.monitors[sensor]
            block = record.get(SENSORS[DIRECTORIES[sensor].lower()][1])
            missing_reason = None
            if not isinstance(block, dict) or block.get("dropout") is not True:
                missing_reason = "Native capture contains no measured reading or frame"
            if seconds < self.last_sample.get(sensor, -1):
                # A late file contributes to accounting and replay, but cannot roll live readings backward.
                historical = replace(monitor, last_value=None, repeated=0)
                historical.record(seconds, obs, missing_reason=missing_reason)
                monitor.expected, monitor.received = historical.expected, historical.received
                monitor.dropout, monitor.invalid = historical.dropout, historical.invalid
                continue
            self.last_sample[sensor] = seconds
            monitor.last_capture_at = obs.timestamp
            if monitor.record(seconds, obs, missing_reason=missing_reason) and (
                elapsed_s - seconds < monitor.config.stale_intervals * monitor.config.interval_s
            ):
                valid.append(obs)
        return valid

    def _observation(self, record: dict, path: Path) -> Observation:
        row = observation_from_record(record, path, region_id=self.run.scenario.region_id)
        height = record["pose"]["wgs84"].get("altitude_m")
        if not isinstance(height, (int, float)) or isinstance(height, bool) or not math.isfinite(height):
            raise ValueError("Capture lacks a finite geographic altitude")
        row.update(patrol_id=self.run.id, zone_id=self.zone_of(GeoPoint.model_validate(row["position"])), image_uri=None)
        frame = frame_path(record, path)
        if frame is not None:
            if self.images is None:
                raise ValueError("Native frame storage is unavailable")
            if frame.stat().st_size > MAX_IMAGE_SIZE_BYTES:
                raise ValueError("Camera frame exceeds the 10 MiB media limit")
            content_type = mimetypes.guess_type(frame.name)[0]
            if content_type not in {"image/png", "image/jpeg", "image/webp"}:
                raise ValueError("Unsupported camera frame format")
            key = f"{row['id']}{frame.suffix.lower()}"
            self.images.put(key, frame.read_bytes(), content_type)
            row["image_uri"] = f"/media/{key}"
        return Observation.model_validate(row)

    def health(self, elapsed_s: float) -> list[SensorHealth]:
        result = []
        for sensor, monitor in self.monitors.items():
            snapshot = monitor.snapshot(elapsed_s)
            due = max(monitor.expected, math.floor((elapsed_s + 1e-6) / monitor.config.interval_s))
            update = {"expected": due, "missing": due - monitor.received}
            if due > monitor.expected:
                if monitor.last_good_s is None:
                    update["reason"] = f"Awaiting native {DIRECTORIES[sensor]} export ({due} due)"
                elif snapshot.status == "good" and elapsed_s - monitor.last_good_s >= monitor.config.interval_s:
                    update.update(status="degraded", reason="Scheduled native capture has not arrived")
            result.append(snapshot.model_copy(update=update))
        return result

    def record_pose(self, elapsed_s: float, *, position: GeoPoint, altitude_above_home_m: float,
                    battery_pct: float, mode: str, captured_at: datetime, zone: str | None = None,
                    risk_status: str = "Awaiting fresh native measurements", forecast: dict | None = None,
                    **details) -> None:
        """Write the native ACK pose without extrapolating through a disconnected period."""
        if self.previous_position is not None and self.previous_altitude is not None:
            horizontal = haversine_m(self.previous_position, position)
            self.distance += math.hypot(horizontal, altitude_above_home_m - self.previous_altitude)
        self.previous_position, self.previous_altitude = position, altitude_above_home_m
        area = zone or self.zone_of(position)
        if area != "outside-scenario":
            self.visited.add(area)
        self.journal.event(MissionEvent(run_id=self.run.id, sim_s=elapsed_s, kind="telemetry", data={
            **details, "source": "unreal", "position": position.model_dump(mode="json"),
            "altitude_datum": "WGS84", "altitude_above_home_m": altitude_above_home_m,
            "capture_at": captured_at.isoformat(), "battery_pct": battery_pct, "mode": mode,
            "zone": area, "coverage_zones": sorted(self.visited), "distance_m": self.distance,
            "health": [item.model_dump(mode="json") for item in self.health(elapsed_s)],
            "risk_status": risk_status, "forecast": forecast or {},
        }))
