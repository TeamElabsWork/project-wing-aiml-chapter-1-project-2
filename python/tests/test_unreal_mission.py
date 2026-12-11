import json
from datetime import timedelta
from pathlib import Path
from threading import Event, Thread

import pytest
from aerosentinel.autonomy.mission_runtime import SIMULATION_EPOCH
from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge, UnrealAgentObservation
from aerosentinel.autonomy.unreal_mission import NativeWorld, UnrealMission, bridge_directory
from aerosentinel.geosim.starters import valley_starter
from aerosentinel.intelligence.mission_models import MissionModels
from aerosentinel.storage.experiments import ExperimentJournal
from aerosentinel_schemas import utcnow
from aerosentinel_schemas.experiments import ExperimentRun, MissionCommand, MissionPlan, RunStatus


def world_status(tmp_path):
    return dict(protocol="aero.mission-bridge/1", instance="world-instance", level="L_AeroValley",
                utc=utcnow().isoformat(), busy=False, records_dir=str(tmp_path / "data"), drone_id="DRN-001",
                home={"lat": 27.0382314, "lon": 88.2636994, "alt_m": 1912.4}, max_speed_mps=30,
                max_range_m=800, max_above_home_m=400, battery_pct_per_s=0.073, engine_version="test")


def test_bridge_directory_uses_active_project_path_and_nonempty_override(monkeypatch, tmp_path):
    monkeypatch.delenv("AEROSENTINEL_UNREAL_BRIDGE_DIR", raising=False)
    project = Path(__file__).resolve().parents[2] / "unreal" / "AeroSentineal 5.8 - 5"
    assert bridge_directory() == project / "Simulation" / "AgentBridge"

    monkeypatch.setenv("AEROSENTINEL_UNREAL_BRIDGE_DIR", str(tmp_path))
    assert bridge_directory() == tmp_path

    monkeypatch.setenv("AEROSENTINEL_UNREAL_BRIDGE_DIR", " ")
    assert bridge_directory() == project / "Simulation" / "AgentBridge"


def test_stale_world_and_wrong_level(tmp_path):
    status = tmp_path / "status.json"
    fields = world_status(tmp_path)
    status.write_text(json.dumps({**fields, "utc": (utcnow() - timedelta(seconds=10)).isoformat()}))
    with pytest.raises(ConnectionError, match="stale"):
        NativeWorld.read(tmp_path)
    status.write_text(json.dumps({**fields, "level": "DifferentMap"}))
    with pytest.raises(ConnectionError, match="DifferentMap"):
        NativeWorld.read(tmp_path)
    world = NativeWorld.model_validate(fields)
    scenario = valley_starter(world.home)
    generated = world.route(scenario, MissionPlan())["waypoints"]
    assert world.route(scenario, MissionPlan(waypoints=generated))["waypoints"] == generated


def test_missing_or_wrong_native_receipt_cannot_apply_action(tmp_path):
    world = NativeWorld.model_validate(world_status(tmp_path))
    scenario = valley_starter(world.home)
    bridge = UnrealAgentBridge(tmp_path, timeout_seconds=0.3, poll_interval_seconds=0.005)
    stopped = Event()

    def wrong_receipt():
        while not stopped.wait(0.005):
            if not bridge.action_path.exists():
                continue
            payload = json.loads(bridge.action_path.read_text())
            bridge.observation_path.write_text(json.dumps({
                "step": payload["step"], "session": payload["session"], "instance": world.instance,
                "command_id": "unrelated-command", "scenario_run_id": "another-run",
            }))
            return
    thread = Thread(target=wrong_receipt)
    thread.start()
    try:
        with pytest.raises(TimeoutError, match="did not acknowledge"):
            bridge.reset(scenario=scenario, run_id="run-valley", instance=world.instance, command_id="start-valley")
        assert bridge.done
    finally:
        stopped.set()
        thread.join()


def test_waiting_for_receipt_does_not_open_the_previous_unreal_step(tmp_path, monkeypatch):
    bridge = UnrealAgentBridge(tmp_path, timeout_seconds=1, poll_interval_seconds=0.005)
    bridge.observation_path.write_text(json.dumps({"session": "old", "step": 0}), encoding="utf-8")
    original_read = Path.read_text
    reads = []

    def track_read(path, *args, **kwargs):
        if path == bridge.observation_path:
            reads.append(path.stat().st_size)
        return original_read(path, *args, **kwargs)

    monkeypatch.setattr(Path, "read_text", track_read)
    stop = Event()

    def publish():
        while not stop.wait(0.005) and not bridge.action_path.exists():
            pass
        if stop.wait(0.1):
            return
        action = json.loads(bridge.action_path.read_text(encoding="utf-8"))
        bridge.observation_path.write_text(json.dumps({
            "session": action["session"], "step": 0, "state": 1, "episode_seconds": 0,
            "goal_radius_cm": 2, "pos": [0, 0, 0], "vel": [0, 0, 0], "yaw": 0,
            "step_duration_seconds": 0.1, "obs": [0], "reward": 0, "terminated": False, "truncated": False,
        }), encoding="utf-8")

    thread = Thread(target=publish)
    thread.start()
    try:
        assert bridge.reset().step == 0
        assert reads == [bridge.observation_path.stat().st_size]
    finally:
        stop.set()
        thread.join()


def test_persisted_acceptance_then_native_ack_and_shutdown(tmp_path, monkeypatch):
    world = NativeWorld.model_validate(world_status(tmp_path))
    scenario = valley_starter(world.home)
    plan = MissionPlan(waypoints=[world.home], altitude_agl_m=10)
    models = MissionModels(plan)
    journal = ExperimentJournal(":memory:")
    run = ExperimentRun(scenario=scenario, plan=plan, simulator="unreal", simulator_version="test",
                        simulation_epoch=SIMULATION_EPOCH, detector=models.detector_identity, risk_model=models.risk_identity)
    bridge = UnrealAgentBridge(tmp_path, timeout_seconds=1)
    runtime = UnrealMission(run, models, journal, world, bridge, None)
    observed_commands = []
    observed_waypoints = {}

    def exchange(action, expires_at=None):
        # A separate API reader can observe the durable accepted state while the worker waits for this peer.
        cmd_id = action.get("command_id")
        if cmd_id:
            persisted = next(a for a in journal.commands(run.id) if a.command.id == cmd_id)
            assert persisted.state == "accepted"
            assert expires_at == persisted.expires_at
            observed_commands.append(cmd_id)
            if "target" in action:
                observed_waypoints[cmd_id] = action["target"]
        time_s = action["step"] * 0.5
        return UnrealAgentObservation(
            session=action["session"], step=action["step"], state=1, episode_seconds=time_s, goal_radius_cm=2,
            position=(0, 0, 0), velocity=(0, 0, 0), yaw=0, step_duration_seconds=.5, values=(0,),
            reward=0, terminated=False, truncated=False, scenario_run_id=run.id, geographic_position=world.home,
            above_home_m=0, battery_pct=100, captured_at=SIMULATION_EPOCH + timedelta(seconds=time_s),
            target_reached=not action.get("reset"), owns_drone=not action.get("stop"),
            capture_counts={"WaterLevel": 1} if action.get("stop") else {},
        )
    bridge._exchange = exchange
    second_target = world.home.model_copy(update={"lat": world.home.lat + 0.0002})
    investigations = []
    for action, target in [("start", None), ("investigate", world.home), ("investigate", second_target),
                           ("resume", None), ("stop", None)]:
        command = MissionCommand(run_id=run.id, drone_id=plan.drone_id, action=action, target=target)
        with journal.transaction():
            runtime.enqueue(command)
        runtime.step()
        assert journal.commands(run.id)[-1].state == "applied"
        assert observed_commands[-1] == command.id
        if action == "investigate":
            investigations.append(command.id)
            assert observed_waypoints[command.id]["lat"] == target.lat
    # A rendered sidecar may arrive after the terminal pose. Publish it on the second drain poll.
    attempts = []
    def late_publish(elapsed_s, *, force=False):
        attempts.append((elapsed_s, force))
        if len(attempts) == 2:
            runtime.telemetry.monitors["water_level"].expected = 1
        return []
    monkeypatch.setattr(runtime.telemetry, "poll", late_publish)
    runtime.step()
    assert runtime.run.status == RunStatus.CANCELLED
    assert runtime.bridge.done and not runtime.connected
    assert [e.data["bridge_step"] for e in journal.events(run.id, 0.5, kinds=("telemetry",))] == [0, 1]
    assert len(observed_commands) == 5
    investigation_events = journal.events(run.id, runtime.run.sim_s, kinds=("investigation",))
    assert [(event.data["command_id"], event.data["outcome"]) for event in investigation_events] == [
        (investigations[0], "started"), (investigations[0], "interrupted"),
        (investigations[1], "started"), (investigations[1], "interrupted"),
    ]
    exported = journal.events(run.id, runtime.run.sim_s, kinds=("native_export",))
    assert exported[0].data["missing_at_close"] == {}
    assert attempts == [(runtime.run.sim_s, True)] * 2
