"""Configured flood/fire phases, numerical sensors and reproducible faults."""
from __future__ import annotations

import hashlib
import math
import random
from datetime import datetime

from aerosentinel_schemas import GeoPoint, HazardType, SensorType
from aerosentinel_schemas.experiments import HazardDefinition, ScenarioDefinition
from aerosentinel_schemas.geo import haversine_m

from .world import GridZones

# First key is the primary channel, in its named units. Noise, bias, jump and stuck checks use it.
CHANNELS = {
    SensorType.WATER_LEVEL: {"water_depth_m": (0, 20, 1.5)},
    SensorType.RAINFALL: {"rainfall_mm_per_hour": (0, 350, 100)},
    SensorType.SOIL_MOISTURE: {"soil_moisture_fraction": (0, 1, 0.35)},
    SensorType.WEATHER: {
        "air_temperature_c": (-80, 80, 20), "wind_speed_mps": (0, 85, 30), "visibility_m": (0, 25000, 15000),
    },
    SensorType.THERMAL: {"surface_temp_c": (-80, 1200, 650)},
    SensorType.RGB: {"fire_area_m2": (0, 80_000_000, 1_000_000)},
    SensorType.SEISMIC: {"seismic_intensity": (0, 1, 0.25)},
}


def hazard_level(hazard: HazardDefinition, seconds: float) -> float:
    elapsed = seconds - hazard.trigger_s
    if elapsed < 0:
        return 0.0
    if elapsed < hazard.development_s:
        return elapsed / hazard.development_s
    elapsed -= hazard.development_s
    if elapsed <= hazard.peak_s:
        return 1.0
    return max(0.0, 1 - (elapsed - hazard.peak_s) / hazard.recession_s) if hazard.recession_s else 0.0


class ScenarioWorld:
    def __init__(self, scenario: ScenarioDefinition, epoch: datetime) -> None:
        self.scenario, self.epoch = scenario, epoch
        self.zones = GridZones(scenario.region_id, scenario.bounds, scenario.zone_rows, scenario.zone_cols)

    def zone_of(self, point: GeoPoint) -> str:
        return self.zones.zone_of(point)

    def ground_truth(self, point: GeoPoint, t: datetime) -> dict[HazardType, float]:
        return self._field(point, (t - self.epoch).total_seconds())

    def _field(self, point: GeoPoint, seconds: float) -> dict[HazardType, float]:
        field: dict[HazardType, float] = {}
        for hazard in self.scenario.hazards:
            level = hazard_level(hazard, seconds)
            footprint = hazard.radius_m * (0.25 + 0.75 * level)
            local = level * max(0.0, 1 - haversine_m(point, hazard.location) / footprint)
            kind = HazardType(hazard.kind)
            maximum = hazard.peak_depth_m if hazard.peak_depth_m is not None else hazard.peak_intensity
            if local > 0 and maximum is not None:
                field[kind] = max(field.get(kind, 0), local * maximum)
        return field

    def sample(self, point: GeoPoint, t: datetime, sensors: list[SensorType]) -> dict[SensorType, dict[str, float]]:
        seconds = (t - self.epoch).total_seconds()
        field = self._field(point, seconds)
        flood, fire = field.get(HazardType.FLOOD, 0), field.get(HazardType.FIRE, 0)
        settings = self.scenario.weather
        rain, wind, temp = {"clear": (0.0, 2.0, 24.0), "storm": (22.0, 9.0, 20.0),
                            "dry_wind": (0.0, 7.0, 34.0)}[settings.preset]
        rain = settings.rainfall_mm_h if settings.rainfall_mm_h is not None else rain
        temp = settings.air_temperature_c if settings.air_temperature_c is not None else temp
        wind = settings.wind_speed_mps if settings.wind_speed_mps is not None else wind
        if settings.end_wind_speed_mps is not None:
            wind += (settings.end_wind_speed_mps - wind) * min(1, seconds / self.scenario.duration_s)
        nominal = {
            SensorType.WATER_LEVEL: {"water_depth_m": flood},
            SensorType.RAINFALL: {"rainfall_mm_per_hour": rain},
            SensorType.SOIL_MOISTURE: {"soil_moisture_fraction": min(1, 0.3 + 0.015 * rain + 0.18 * flood)},
            SensorType.WEATHER: {"air_temperature_c": temp, "wind_speed_mps": wind,
                                 "visibility_m": max(50, 12000 - 50 * rain - 8500 * fire)},
            SensorType.THERMAL: {"surface_temp_c": temp + 520 * fire},
            SensorType.RGB: {"fire_area_m2": math.pi * 100**2 * fire},
        }
        result = {}
        for sensor in sensors:
            config = self.scenario.sensors[sensor]
            key = f"{self.scenario.seed}|{seconds:.6f}|{sensor.value}"
            rng = random.Random(int.from_bytes(hashlib.sha256(key.encode()).digest()[:8], "big"))
            if config.outage_start_s is not None and config.outage_start_s <= seconds < config.outage_end_s:
                continue
            if rng.random() < config.dropout:
                continue
            readings = nominal[sensor]
            primary = next(iter(readings))
            raw = readings[primary] + config.bias + rng.gauss(0, config.noise_sd)
            # Physical channels saturate at their lower instrument bound. Upper excursions are flagged.
            readings[primary] = max(CHANNELS[sensor][primary][0], raw)
            result[sensor] = readings
        return result
