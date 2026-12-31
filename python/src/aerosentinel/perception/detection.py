"""D1: detectors. Everything returns `Detection` contracts so models are swappable."""
from __future__ import annotations

import math
import os
from typing import Protocol

from aerosentinel_schemas import Detection, HazardType, Observation


class Detector(Protocol):
    def detect(self, obs: Observation) -> list[Detection]: ...


class ThresholdDetector:
    """Baseline for scalar sensors: water level above a threshold => FLOOD."""
    version = "threshold-0.1"

    def __init__(self, water_level_m: float = 0.3) -> None:
        self.thr = water_level_m

    def detect(self, obs: Observation) -> list[Detection]:
        detections = []
        water_level = next(
            (
                obs.readings[key]
                for key in ("water_level_m", "water_depth_m")
                if key in obs.readings and math.isfinite(obs.readings[key])
            ),
            None,
        )
        if water_level is not None and math.isfinite(water_level) and water_level >= self.thr:
            confidence = min(1.0, 0.5 + (water_level - self.thr) / 2)
            detections.append(self._detection(obs, HazardType.FLOOD, confidence))

        # Scalar observations can carry direct evidence for other hazards too.
        # Keep aliases aligned with the readings consumed by D2 measurements.
        direct_signals = (
            (HazardType.FIRE, ("fire_area_m2", "burn_area_m2")),
            (HazardType.SMOKE, ("smoke_density",)),
            (HazardType.LANDSLIDE, ("landslide_area_m2",)),
            (HazardType.STRUCTURAL_CRACK, ("crack_length_mm", "crack_width_mm")),
        )
        for hazard, keys in direct_signals:
            value = next(
                (
                    obs.readings[key]
                    for key in keys
                    if key in obs.readings
                    and math.isfinite(obs.readings[key])
                    and obs.readings[key] > 0
                ),
                None,
            )
            if value is not None:
                detections.append(self._detection(obs, hazard, 0.75))
        return detections

    def _detection(self, obs: Observation, hazard: HazardType, confidence: float) -> Detection:
        return Detection(
            observation_id=obs.id,
            hazard=hazard,
            confidence=confidence,
            geo=obs.position,
            model_version=self.version,
        )


class YoloDetector:
    """Image detector (flood / fire / smoke / landslide / cracks) on Ultralytics YOLO.

    Needs `pip install -e "python[ml]"`. Train with perception/train_yolo.py.
    """
    CLASS_TO_HAZARD = {"flood": HazardType.FLOOD, "fire": HazardType.FIRE, "smoke": HazardType.SMOKE,
                       "landslide": HazardType.LANDSLIDE, "crack": HazardType.STRUCTURAL_CRACK,
                       # The names Unreal's label files use. Its Earthquake, StormDamage and Avalanche
                       # classes have no image hazard here.
                       "Flood": HazardType.FLOOD, "ForestFire": HazardType.FIRE,
                       "Landslide": HazardType.LANDSLIDE, "StructuralDamage": HazardType.STRUCTURAL_CRACK}

    def __init__(self, weights: str, conf: float = 0.25) -> None:
        os.environ.setdefault("YOLO_OFFLINE", "true")  # weights are local; send no usage statistics
        from ultralytics import YOLO  # lazy: heavy import
        self.model, self.conf, self.version = YOLO(weights), conf, f"yolo:{weights}"

    def detect(self, obs: Observation) -> list[Detection]:
        if not obs.image_uri:
            return []
        out: list[Detection] = []
        for r in self.model.predict(obs.image_uri, conf=self.conf, verbose=False):
            for box in r.boxes:
                name = r.names[int(box.cls)]
                if name in self.CLASS_TO_HAZARD:
                    x, y, w, h = box.xywhn[0].tolist()
                    out.append(Detection(observation_id=obs.id, hazard=self.CLASS_TO_HAZARD[name],
                                         confidence=float(box.conf), bbox_xywh=(x, y, w, h),
                                         geo=obs.position, model_version=self.version))
        return out
