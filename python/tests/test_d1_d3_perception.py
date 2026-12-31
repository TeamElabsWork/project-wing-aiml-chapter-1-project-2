from datetime import datetime, timedelta, timezone

import pytest
from aerosentinel.intelligence.anomaly_history import (
    AnomalyHistory,
)
from aerosentinel.intelligence.image_temporal import (
    ImageTemporalDetector,
)
from aerosentinel.perception.measurement import (
    bbox_to_pixels,
    calculate_bbox_coverage,
)
from aerosentinel.perception.measurement_history import (
    MeasurementHistory,
)
from aerosentinel_schemas import (
    Detection,
    GeoPoint,
    HazardType,
    Observation,
)


# Create a controlled observation for history tests
def create_observation(index):

    return Observation(
        id=f"obs-test-{index}",
        region_id="region-001",
        zone_id="region-001/z-01",
        patrol_id="test-patrol",
        sensor="rgb",
        timestamp=datetime(
            2026, 1, 1, tzinfo=timezone.utc
        ) + timedelta(days=index),
        position=GeoPoint(
            lat=20.35,
            lon=85.82,
            alt_m=30
        )
    )


# Verify normalized bounding box conversion
def test_bbox_conversion():

    coordinates = bbox_to_pixels(
        (0.5, 0.5, 0.5, 0.5),
        100,
        100
    )

    assert coordinates == (25, 25, 75, 75)


# Verify overlapping bounding boxes are not counted twice
def test_bbox_union_coverage():

    detections = [
        Detection(
            observation_id="obs-test",
            hazard=HazardType.FIRE,
            confidence=0.9,
            bbox_xywh=(0.5, 0.5, 0.5, 0.5),
            model_version="test-model"
        )
        for _ in range(2)
    ]

    area, coverage = calculate_bbox_coverage(
        detections,
        100,
        100
    )

    assert area == 2500
    assert coverage == pytest.approx(25.0)


# Verify measurement history retention and ordering
def test_measurement_history():

    history = MeasurementHistory(max_samples=2)

    for index in [2, 0, 1]:

        history.add(
            create_observation(index),
            {
                "fire": {
                    "coverage_percentage": float(index)
                }
            },
            "test-model"
        )

    values = history.get_coverage_series(
        "region-001",
        "region-001/z-01",
        "test-patrol",
        "fire",
        "test-model"
    )

    assert values == [1.0, 2.0]


# Verify duplicate measurements are replaced
def test_measurement_duplicate():

    history = MeasurementHistory()

    observation = create_observation(0)

    for coverage in [10.0, 20.0]:

        history.add(
            observation,
            {
                "fire": {
                    "coverage_percentage": coverage
                }
            },
            "test-model"
        )

    values = history.get_coverage_series(
        "region-001",
        "region-001/z-01",
        "test-patrol",
        "fire",
        "test-model"
    )

    assert values == [20.0]


# Verify statistical anomaly filtering
def test_anomaly_history():

    history = AnomalyHistory()

    for index in range(2):

        history.add(
            create_observation(index),
            {
                "fire": {
                    "is_anomaly": index == 1,
                    "prediction": -1 if index == 1 else 1
                }
            },
            "test-model"
        )

    records = history.get_records(
        region_id="region-001",
        hazard="fire",
        anomalies_only=True
    )

    assert len(records) == 1
    assert records[0]["result"]["is_anomaly"] is True


# Verify temporal anomaly detection on controlled data
def test_temporal_detection():

    pytest.importorskip("scipy")

    detector = ImageTemporalDetector()

    baseline = [
        10.0, 10.5, 9.5, 10.2, 9.8,
        10.1, 9.9, 10.3, 9.7, 10.0
    ]

    values = baseline + [
        value + 20 for value in baseline
    ]

    records = [
        {
            "timestamp": create_observation(index).timestamp,
            "features": {
                "coverage_percentage": value
            }
        }
        for index, value in enumerate(values)
    ]

    results = detector.analyse_all(records)

    assert len(results["zscore_events"]) > 0
    assert len(results["cusum_events"]) > 0
    assert len(results["change_point_events"]) > 0
    assert results["trend"]["direction"] == "increasing"


# Verify insufficient temporal history
def test_insufficient_temporal_history():

    pytest.importorskip("scipy")

    detector = ImageTemporalDetector()

    results = detector.analyse_all([])

    assert results["sample_count"] == 0
    assert results["zscore_events"] == []
    assert results["cusum_events"] == []
    assert results["change_point_events"] == []
    assert results["trend"] is None

def test_detector_trained_on_unreal_labels_reports_app_hazards():
    from types import SimpleNamespace

    import numpy as np
    from aerosentinel.perception.detection import YoloDetector

    names = {0: "Flood", 1: "ForestFire", 2: "Landslide", 3: "StructuralDamage", 4: "Earthquake", 5: "StormDamage", 6: "Avalanche"}
    boxes = [SimpleNamespace(cls=index, conf=0.9, xywhn=np.array([[0.5, 0.5, 0.2, 0.2]])) for index in names]
    detector = object.__new__(YoloDetector)
    detector.model = SimpleNamespace(predict=lambda *_a, **_k: [SimpleNamespace(names=names, boxes=boxes)])
    detector.conf, detector.version = 0.25, "yolo:test"
    observation = SimpleNamespace(id="obs-1", image_uri="frame.png", position=None)

    assert [item.hazard.value for item in detector.detect(observation)] == [
        "flood", "fire", "landslide", "structural_crack"
    ]
