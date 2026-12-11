"""D2 (image): colour segmentation and calibrated area estimates for flood and fire.

Pure NumPy so it runs without the ML extras. These are classical heuristics meant as a calibrated,
explainable baseline and a cross-check on the learned detector; they are tuned for the Unreal
virtual camera and will need re-tuning on real imagery (see Plan 2, H8).
"""
from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np
from aerosentinel_schemas import Detection, HazardType, Measurement


def gsd_m_per_px(altitude_m: float, *, sensor_width_mm: float, focal_length_mm: float,
                 image_width_px: int) -> float:
    """Ground sample distance of a nadir camera: metres of ground per pixel."""
    if (
        any(not math.isfinite(value) for value in (altitude_m, sensor_width_mm, focal_length_mm))
        or not isinstance(image_width_px, int)
        or isinstance(image_width_px, bool)
        or min(altitude_m, sensor_width_mm, focal_length_mm, image_width_px) <= 0
    ):
        raise ValueError("altitude, sensor width, focal length and image width must be positive")
    return altitude_m * sensor_width_mm / (focal_length_mm * image_width_px)


def _rgb(image: np.ndarray) -> np.ndarray:
    arr = np.asarray(image)
    if arr.ndim != 3 or arr.shape[2] < 3 or arr.shape[0] == 0 or arr.shape[1] == 0:
        raise ValueError("image must be H x W x 3 (RGB)")
    if not np.issubdtype(arr.dtype, np.number) or not np.isfinite(arr).all():
        raise ValueError("image must contain finite numeric pixel values")
    return np.clip(arr[..., :3], 0, 255).astype(np.uint8)


def water_mask(image: np.ndarray, *, blue_margin: int = 20, max_brightness: int = 230) -> np.ndarray:
    """Pixels where blue clearly dominates red and green (open or flood water)."""
    rgb = _rgb(image)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    return (b > r + blue_margin) & (b > g + blue_margin // 2) & (rgb.max(axis=2) <= max_brightness)


def fire_mask(image: np.ndarray, *, red_min: int = 200, red_green_gap: int = 60) -> np.ndarray:
    """Bright orange/red pixels: high red, noticeably less green, least blue."""
    rgb = _rgb(image)
    r, g, b = rgb[..., 0], rgb[..., 1], rgb[..., 2]
    return (r >= red_min) & (r - g >= red_green_gap) & (g >= b)


def restrict_to_bbox(mask: np.ndarray, bbox_xywh: tuple[float, float, float, float]) -> np.ndarray:
    """Zero the mask outside a normalised centre-format box (the YOLO convention)."""
    if mask.ndim != 2 or len(bbox_xywh) != 4:
        raise ValueError("mask must be two-dimensional and bbox must contain four values")
    if any(not math.isfinite(value) for value in bbox_xywh):
        raise ValueError("bbox values must be finite")
    h, w = mask.shape
    xc, yc, bw, bh = bbox_xywh
    if not 0 <= xc <= 1 or not 0 <= yc <= 1 or not 0 < bw <= 1 or not 0 < bh <= 1:
        raise ValueError("bbox centre must be normalized and width and height in (0, 1]")
    x1, x2 = max(0, math.floor((xc - bw / 2) * w)), min(w, math.ceil((xc + bw / 2) * w))
    y1, y2 = max(0, math.floor((yc - bh / 2) * h)), min(h, math.ceil((yc + bh / 2) * h))
    out = np.zeros_like(mask)
    out[y1:y2, x1:x2] = mask[y1:y2, x1:x2]
    return out


def boundary_pixels(mask: np.ndarray) -> int:
    """Mask pixels with at least one 4-neighbour outside the mask: where the area is uncertain."""
    m = np.pad(mask, 1, constant_values=False)
    inner = m[1:-1, 1:-1] & m[:-2, 1:-1] & m[2:, 1:-1] & m[1:-1, :-2] & m[1:-1, 2:]
    return int((mask & ~inner).sum())


@dataclass(frozen=True)
class MaskStats:
    pixels: int
    fraction: float
    area_m2: float
    uncertainty_m2: float


def mask_stats(mask: np.ndarray, gsd: float) -> MaskStats:
    if mask.ndim != 2:
        raise ValueError("mask must be two-dimensional")
    if not math.isfinite(gsd) or gsd <= 0:
        raise ValueError("gsd must be finite and positive")
    px = int(mask.sum())
    cell = gsd * gsd
    return MaskStats(px, px / mask.size if mask.size else 0.0, px * cell, boundary_pixels(mask) * cell / 2.0)


_MASKS = {HazardType.FLOOD: (water_mask, "flooded_area"), HazardType.FIRE: (fire_mask, "burn_area")}


def measure_from_image(det: Detection, image: np.ndarray, gsd: float, *,
                       min_pixels: int = 25) -> Measurement | None:
    """Area of the hazard inside the detection box (or the whole frame if it has none).

    Returns None for hazards without a segmenter or when too few pixels match to be trusted.
    """
    if not isinstance(min_pixels, int) or isinstance(min_pixels, bool) or min_pixels < 1:
        raise ValueError("min_pixels must be a positive integer")
    if not math.isfinite(gsd) or gsd <= 0:
        raise ValueError("gsd must be finite and positive")
    if det.hazard not in _MASKS:
        return None
    segment, metric = _MASKS[det.hazard]
    mask = segment(image)
    if det.bbox_xywh is not None:
        mask = restrict_to_bbox(mask, det.bbox_xywh)
    stats = mask_stats(mask, gsd)
    if stats.pixels < min_pixels:
        return None
    return Measurement(detection_id=det.id, metric=metric, value=stats.area_m2, unit="m2",
                       uncertainty=stats.uncertainty_m2)
