import time

import pytest
from aerosentinel.api.app import create_app
from aerosentinel.storage.repository import InMemoryRepository
from fastapi.testclient import TestClient
from starlette.websockets import WebSocketDisconnect


@pytest.fixture
def make_client(monkeypatch, tmp_path):
    monkeypatch.delenv("OBJECT_STORE_URL", raising=False)
    monkeypatch.setenv("AEROSENTINEL_MEDIA_DIR", str(tmp_path))

    def _make(api_key=None):
        if api_key is None:
            monkeypatch.delenv("AEROSENTINEL_API_KEY", raising=False)
        else:
            monkeypatch.setenv("AEROSENTINEL_API_KEY", api_key)
        return TestClient(create_app(InMemoryRepository()))

    return _make


def test_open_when_no_key_configured(make_client):
    assert make_client().get("/regions").status_code == 200


def test_health_stays_open(make_client):
    assert make_client("secret").get("/health").status_code == 200


def test_missing_key_rejected(make_client):
    assert make_client("secret").get("/regions").status_code == 401


def test_wrong_key_rejected(make_client):
    response = make_client("secret").get("/regions", headers={"X-API-Key": "nope"})
    assert response.status_code == 401


def test_correct_key_accepted(make_client):
    response = make_client("secret").get("/regions", headers={"X-API-Key": "secret"})
    assert response.status_code == 200


def test_write_endpoint_protected(make_client):
    assert make_client("secret").post("/observations", json=[]).status_code == 401


def test_websocket_requires_key(make_client):
    client = make_client("secret")
    with pytest.raises(WebSocketDisconnect):
        with client.websocket_connect("/ws/alerts"):
            pass
    with client.websocket_connect("/ws/alerts?api_key=secret"):
        pass


def test_deferred_ingest_is_replayed_with_the_original_observation_id(make_client, monkeypatch):
    class FailOnceRepo(InMemoryRepository):
        def __init__(self):
            super().__init__()
            self.fail = True

        def add_observations(self, observations):
            if self.fail:
                self.fail = False
                raise ConnectionError("temporary storage failure")
            super().add_observations(observations)

    monkeypatch.setenv("AEROSENTINEL_DLQ_REPLAY_INTERVAL_S", "0.01")
    repo = FailOnceRepo()
    app = create_app(repo)
    with TestClient(app) as client:
        response = client.post("/observations", json=[{
            "region_id": "r1",
            "zone_id": "r1/z-00",
            "patrol_id": "p1",
            "sensor": "water_level",
            "timestamp": "2026-06-01T00:00:00Z",
            "position": {"lat": 22.5, "lon": 88.3},
            "readings": {"water_level_m": 0.4},
        }])
        assert response.status_code == 200
        assert response.json()["deferred"] == 1
        queued_id = app.state.dead_letters.list()[0].payload["id"]

        deadline = time.monotonic() + 1
        while not repo.observations("r1/z-00") and time.monotonic() < deadline:
            time.sleep(0.01)

        recovered = repo.observations("r1/z-00")
        assert len(recovered) == 1
        assert recovered[0].id == queued_id
