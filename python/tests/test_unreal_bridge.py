from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

from scripts.ingest_unreal_records import ingest_once, observation_from_record


def test_cli_region_id_uses_environment_default_and_explicit_override(monkeypatch, tmp_path):
    from scripts import ingest_unreal_records as bridge

    monkeypatch.delenv("UNREAL_DATASET_ROOT", raising=False)
    selected_regions = []
    monkeypatch.setattr(
        bridge,
        "ingest_once",
        lambda *_args, **kwargs: (selected_regions.append(kwargs["region_id"]) or (0, 0)),
    )
    monkeypatch.setattr(sys, "argv", ["ingest_unreal_records.py", "--data", str(tmp_path)])
    monkeypatch.delenv("UNREAL_REGION_ID", raising=False)
    bridge.main()
    assert selected_regions[-1] == "darjeeling-live"

    monkeypatch.setenv("UNREAL_REGION_ID", "configured-region")
    bridge.main()
    assert selected_regions[-1] == "configured-region"

    monkeypatch.setattr(
        sys,
        "argv",
        ["ingest_unreal_records.py", "--data", str(tmp_path), "--region-id", "cli-region"],
    )
    bridge.main()
    assert selected_regions[-1] == "cli-region"


def _record(*, sensor: str = "WaterLevel", run_id: str = "run-1") -> dict:
    return {
        "schema": "aero.sensor_record/1",
        "sensor": sensor,
        "scenario_run_id": run_id,
        "sample_index": 12,
        "utc_iso": "2026-11-29T01:00:00Z",
        "pose": {"wgs84": {"latitude": 22.5, "longitude": 88.3, "altitude_m": 40}},
        "region": {"region_id": "River Floodplain"},
        "water_level": {"water_depth_cm_measured": 125.0, "water_depth_cm_ground_truth": 200.0},
    }


def test_record_conversion_uses_measurements_not_ground_truth(tmp_path):
    observation = observation_from_record(_record(), tmp_path / "record.json")

    assert observation["sensor"] == "water_level"
    assert observation["zone_id"] == "region-001/z-river-floodplain"
    assert observation["readings"] == {"water_depth_m": 1.25}
    assert observation["id"] == observation_from_record(_record(), tmp_path / "other.json")["id"]


def test_simultaneous_records_of_two_drones_are_different_observations(tmp_path):
    ids = [observation_from_record({**_record(), **drone}, tmp_path / "sample.json", region_id="valley")["id"]
           for drone in ({}, {"drone_id": "DRN-001"}, {"drone_id": "DRN-001-2"}, {"drone_id": "DRN-001-3"})]
    assert ids[0] == ids[1] and len(set(ids)) == 3


def test_watch_skips_unchanged_files_and_retries_missing_frame(tmp_path, monkeypatch):
    from scripts import ingest_unreal_records as bridge

    root = tmp_path / "frames"
    root.mkdir()
    path = root / "frame.json"
    record = {**_record(sensor="RGB"), "camera": {}, "frame_file": "frame.png"}
    path.write_text(json.dumps(record))
    cache = {}
    options = dict(api_url="http://localhost", region_id="r", state_path=root / "checkpoint.json",
                   known_files=cache)
    monkeypatch.setattr(bridge, "_send_observation", lambda *args: None)
    monkeypatch.setattr(bridge, "_send_image", lambda *args: "/media/frame.png")
    assert ingest_once(root, **options) == (0, 1)
    (root / "frame.png").write_bytes(b"fixture")
    assert ingest_once(root, **options) == (1, 0)
    original = type(path).read_bytes
    reads = []

    def tracked_read(item):
        reads.append(item)
        return original(item)

    monkeypatch.setattr(type(path), "read_bytes", tracked_read)
    assert ingest_once(root, **options) == (0, 0)
    assert not reads
    record["sample_index"] = 101
    path.write_text(json.dumps(record))
    assert ingest_once(root, **options) == (1, 0)
    assert path in reads


def test_ingest_once_forwards_records_and_remembers_file_hashes(tmp_path, monkeypatch):
    from scripts import ingest_unreal_records as bridge

    data = tmp_path / "datasets"
    record_path = data / "WaterLevel" / "DRN-001" / "run-1" / "sample.json"
    record_path.parent.mkdir(parents=True)
    record_path.write_text(json.dumps(_record()), encoding="utf-8")
    calls = []
    monkeypatch.setattr(bridge, "_send_observation", lambda *args: calls.append(args[1]))
    state_path = tmp_path / "state"

    assert ingest_once(data, api_url="http://localhost", region_id="r", state_path=state_path) == (1, 0)
    assert ingest_once(data, api_url="http://localhost", region_id="r", state_path=state_path) == (0, 0)
    assert len(calls) == 1
    assert json.loads(state_path.read_text(encoding="utf-8"))


def test_ingest_once_uploads_frame_before_forwarding_observation(tmp_path, monkeypatch):
    from scripts import ingest_unreal_records as bridge

    data = tmp_path / "datasets"
    record_path = data / "RGB" / "DRN-001" / "run-1" / "sample.json"
    record_path.parent.mkdir(parents=True)
    record = _record(sensor="RGB")
    record["frame_file"] = "frame.png"
    record_path.write_text(json.dumps(record), encoding="utf-8")
    frame = b"\x89PNG\r\n\x1a\nframe"
    (record_path.parent / "frame.png").write_bytes(frame)
    state_path = tmp_path / "state"
    uploaded = []
    forwarded = []

    def send_image(api_url, image_key, content, content_type, timeout):
        uploaded.append((image_key, content, content_type))
        return f"{api_url}/media/{image_key}"

    monkeypatch.setattr(bridge, "_send_image", send_image)
    monkeypatch.setattr(bridge, "_send_observation", lambda _, row, __: forwarded.append(row))

    assert bridge.ingest_once(
        data,
        api_url="http://localhost:8000",
        region_id="r",
        state_path=state_path,
    ) == (1, 0)
    assert uploaded == [("obs-" + bridge.hashlib.sha256(b"run-1|rgb|12").hexdigest()[:20] + ".png", frame, "image/png")]
    assert forwarded[0]["image_uri"] == f"http://localhost:8000/media/{uploaded[0][0]}"


def test_checkpoint_retries_a_windows_sharing_error(tmp_path, monkeypatch):
    from scripts import ingest_unreal_records as bridge

    checkpoint = tmp_path / "state.json"
    checkpoint.write_text("{}", encoding="utf-8")
    original_replace = Path.replace
    attempts = []

    def busy_once(temporary, target):
        attempts.append(temporary)
        if len(attempts) == 1:
            error = PermissionError("checkpoint temporarily open")
            error.winerror = 5
            raise error
        return original_replace(temporary, target)

    monkeypatch.setattr(Path, "replace", busy_once)
    monkeypatch.setattr(bridge.time, "sleep", lambda _: None)
    bridge._save_state(checkpoint, {"sensor.json": "digest"})
    assert len(attempts) == 2
    assert attempts[0] != checkpoint.with_suffix(".json.tmp")
    assert json.loads(checkpoint.read_text(encoding="utf-8")) == {"sensor.json": "digest"}
    assert list(tmp_path.glob("*.tmp")) == []


def test_second_watcher_cannot_claim_same_checkpoint(tmp_path):
    from scripts import ingest_unreal_records as bridge

    checkpoint = tmp_path / "state.json"
    with bridge._claim_checkpoint(checkpoint), pytest.raises(RuntimeError, match="Another sensor watcher"):
        with bridge._claim_checkpoint(checkpoint):
            pytest.fail("second watcher acquired the checkpoint")
    with bridge._claim_checkpoint(checkpoint):
        assert not checkpoint.exists()


def test_ingest_requests_include_optional_api_key_header(monkeypatch):
    from scripts import ingest_unreal_records as bridge

    seen_headers: list[dict[str, str]] = []

    class FakeResponse:
        def __init__(self, payload: dict) -> None:
            self._payload = json.dumps(payload).encode("utf-8")

        def __enter__(self):
            return self

        def __exit__(self, *_):
            return False

        def read(self) -> bytes:
            return self._payload

    def fake_urlopen(request, timeout=10.0):
        seen_headers.append({k.lower(): v for k, v in request.header_items()})
        if request.full_url.endswith("/observations"):
            return FakeResponse({"accepted": 1, "rejected": []})
        return FakeResponse({"image_uri": "/media/frame.png"})

    monkeypatch.setattr(bridge, "urlopen", fake_urlopen)

    bridge._send_image("http://localhost:8000", "frame.png", b"png", "image/png", 5.0)
    bridge._send_observation("http://localhost:8000", {"id": "obs-1"}, 5.0)
    assert "x-api-key" not in seen_headers[0]
    assert "x-api-key" not in seen_headers[1]

    bridge._send_image("http://localhost:8000", "frame.png", b"png", "image/png", 5.0, api_key="secret")
    bridge._send_observation("http://localhost:8000", {"id": "obs-1"}, 5.0, api_key="secret")
    assert seen_headers[2]["x-api-key"] == "secret"
    assert seen_headers[3]["x-api-key"] == "secret"
