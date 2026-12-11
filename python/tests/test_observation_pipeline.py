from datetime import datetime, timedelta, timezone

from aerosentinel.api.app import create_app
from aerosentinel.storage.repository import InMemoryRepository
from aerosentinel_schemas import GeoPoint, Observation, SensorType
from fastapi.testclient import TestClient


def _observation(timestamp: datetime, *, water_depth: float) -> Observation:
    return Observation(
        id=f"obs-{timestamp.timestamp()}",
        region_id="region-001",
        zone_id="region-001/z-river",
        patrol_id="patrol-1",
        sensor=SensorType.WATER_LEVEL,
        timestamp=timestamp,
        position=GeoPoint(lat=22.5, lon=88.3),
        readings={
            "water_depth_m": water_depth,
            "soil_moisture_fraction": 0.9,
            "rainfall_mm_per_hour": 20.0,
        },
    )


def test_ingestion_generates_risk_and_alerts_for_dashboard():
    repository = InMemoryRepository()
    client = TestClient(create_app(repository))
    start = datetime(2026, 11, 29, tzinfo=timezone.utc)
    rows = [
        _observation(start + timedelta(hours=index), water_depth=0.1 + index * 0.1)
        .model_dump(mode="json")
        for index in range(4)
    ]

    with client.websocket_connect("/ws/alerts?region_id=region-001") as websocket:
        response = client.post("/observations", json=rows)
        assert response.status_code == 200
        body = response.json()
        assert body["accepted"] == 4
        assert body["risk_scores"] == 1
        assert body["alerts"] >= 1
        live_alert = websocket.receive_json()

    assert live_alert["region_id"] == "region-001"
    assert client.get("/regions/region-001/risk").json()[0]["score"] > 0.7
    assert client.get("/regions/region-001/alerts").json()


def test_seismic_observation_is_accepted_and_filterable_through_api():
    client = TestClient(create_app(InMemoryRepository()))
    timestamp = datetime(2026, 11, 29, tzinfo=timezone.utc)
    seismic = _observation(timestamp, water_depth=0.0).model_copy(update={
        "id": "obs-seismic-1",
        "sensor": SensorType.SEISMIC,
        "readings": {"seismic_intensity": 0.65},
    })

    response = client.post("/observations", json=[seismic.model_dump(mode="json")])

    assert response.status_code == 200
    assert response.json()["accepted"] == 1
    results = client.get(
        "/regions/region-001/observations",
        params={"sensor": "seismic"},
    ).json()
    assert len(results) == 1
    assert results[0]["sensor"] == "seismic"
    assert results[0]["readings"] == {"seismic_intensity": 0.65}


def test_anomaly_endpoint_returns_timestamped_zone_events():
    repository = InMemoryRepository()
    start = datetime(2026, 11, 29, tzinfo=timezone.utc)
    repository.add_observations(
        [
            _observation(start + timedelta(minutes=index), water_depth=value)
            for index, value in enumerate([1.0, 1.0, 1.0, 1.0, 1.0, 10.0])
        ]
    )
    client = TestClient(create_app(repository))

    response = client.get("/regions/region-001/anomalies", params={"zone_id": "region-001/z-river"})

    assert response.status_code == 200
    assert all(event["zone_id"] == "region-001/z-river" for event in response.json())
    assert any(event["metric"] == "water_depth_m" for event in response.json())


def test_valley_forecasts_cover_all_areas_before_and_after_local_sampling():
    repository = InMemoryRepository()
    client = TestClient(create_app(repository))
    region = "darjeeling-live"
    base = f"/regions/{region}"
    endpoint = f"{base}/forecast-coverage"
    expected = ["forest", "riverfloodplain", "village", "hilly", "industrial"]
    expected_ids = [f"{region}/z-{slug}" for slug in expected]
    initial = client.get(endpoint).json()
    assert [area["zone_id"] for area in initial] == expected_ids
    assert {area["source"] for area in initial} == {"awaiting_readings"}
    assert all(area["forecasts"] == [] for area in initial)
    assert client.get("/monitoring-areas").json()[0]["areas"][1]["label"] == "River and Floodplain"
    assert client.get(f"{base}/observations", params={"zone_id": expected_ids[1]}).json() == []
    assert client.get(f"{base}/observations", params={"zone_id": f"{region}/z-unknown"}).status_code == 404

    t = datetime(2026, 6, 1, tzinfo=timezone.utc)
    rain = _observation(t, water_depth=0.0).model_copy(update={
        "region_id": region, "zone_id": expected_ids[0], "sensor": SensorType.RAINFALL,
        "readings": {"rainfall_mm_per_hour": 25.0},
    })
    assert client.post("/observations", json=[rain.model_dump(mode="json")]).json()["accepted"] == 1
    shared = client.get(endpoint).json()
    assert shared[0]["source"] == "area_readings"
    for area in shared[1:]:
        assert area["source"] == "shared_rainfall"
        forecast = next(score for score in area["forecasts"] if score["hazard"] == "flood")
        assert forecast["zone_id"] == area["zone_id"]
        assert forecast["score"] == shared[0]["forecasts"][0]["score"]
        assert forecast["horizon_hours"] == 24
    assert len(repository.latest_risk(region)) == 1
    assert all(alert.zone_id == expected_ids[0] for alert in repository.alerts(region))

    local = _observation(t + timedelta(seconds=5), water_depth=0.2).model_copy(update={
        "region_id": region, "zone_id": expected_ids[1],
    })
    assert client.post("/observations", json=[local.model_dump(mode="json")]).json()["accepted"] == 1
    updated = client.get(endpoint).json()
    assert updated[1]["source"] == "area_readings"
    assert updated[1]["forecasts"][0]["score"] > shared[1]["forecasts"][0]["score"]
    assert updated[2:] == shared[2:]

    outside_id = f"{region}/z-none"
    outside = _observation(t + timedelta(seconds=10), water_depth=0.0).model_copy(update={
        "region_id": region, "zone_id": outside_id, "sensor": SensorType.TELEMETRY, "readings": {},
    })
    assert client.post("/observations", json=[outside.model_dump(mode="json")]).json()["accepted"] == 1
    assert [area["zone_id"] for area in client.get("/monitoring-areas").json()[0]["areas"]] == expected_ids
    assert client.get(f"{base}/observations", params={"zone_id": outside_id}).json()[0]["id"] == outside.id


def test_landslide_risk_uses_shared_rain_and_recent_soil_from_the_same_patrol():
    client = TestClient(create_app(InMemoryRepository()))
    region = "darjeeling-live"
    hill = f"{region}/z-hilly"
    forest = f"{region}/z-forest"
    endpoint = f"/regions/{region}/forecast-coverage"
    t = datetime(2026, 6, 1, tzinfo=timezone.utc)

    def post(sensor, zone, key, value, offset, patrol="patrol-storm"):
        stamp = t + timedelta(seconds=offset)
        record = _observation(stamp, water_depth=0).model_copy(update={
            "id": f"{patrol}-{zone}-{sensor.value}-{offset}",
            "region_id": region, "zone_id": zone, "patrol_id": patrol,
            "sensor": sensor, "readings": {key: value},
        })
        response = client.post("/observations", json=[record.model_dump(mode="json")])
        assert response.json()["accepted"] == 1

    def landslide(zone=hill):
        area = next(area for area in client.get(endpoint).json() if area["zone_id"] == zone)
        return next(risk["score"] for risk in area["forecasts"] if risk["hazard"] == "landslide"), area["landslide_evidence"]

    post(SensorType.RAINFALL, forest, "rainfall_mm_per_hour", 0, 30)
    dry, _ = landslide()
    post(SensorType.WEATHER, forest, "precipitation_mm_per_hour", 25, 35)
    storm, shared = landslide()
    assert shared["rainfall_source"] == "valley"
    assert shared["soil_moisture_fraction"] is None
    assert storm > dry
    assert storm > landslide(forest)[0]

    post(SensorType.SOIL_MOISTURE, hill, "soil_moisture_fraction", 0.65, 40)
    wet, evidence = landslide()
    assert wet > storm
    assert evidence["soil_moisture_fraction"] == 0.65
    assert evidence["terrain_susceptibility"] == 0.9
    post(SensorType.RAINFALL, forest, "rainfall_mm_per_hour", 0, 45)
    after_storm, evidence = landslide()
    assert dry < after_storm < wet
    assert evidence["soil_moisture_fraction"] == 0.65
    assert client.get(f"/regions/{region}/risk", params={"hazard": "landslide", "zone_id": hill}).json()[0]["score"] == after_storm
    assert all(alert["hazard"] != "landslide" for alert in client.get(f"/regions/{region}/alerts").json())

    post(SensorType.RAINFALL, hill, "rainfall_mm_per_hour", 0, 0, patrol="patrol-restarted-clock")
    reset, fresh = landslide()
    assert reset == dry
    assert fresh["rainfall_source"] == "area"
    assert fresh["soil_moisture_fraction"] is None
