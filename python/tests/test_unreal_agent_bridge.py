import json
import threading
import time

import pytest
from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge


def _run_fake_unreal(bridge_directory, stopped):
    action_path = bridge_directory / "action.json"
    observation_path = bridge_directory / "observation.json"
    last_action = None
    while not stopped.is_set():
        try:
            action = json.loads(action_path.read_text(encoding="utf-8"))
        except (FileNotFoundError, PermissionError, json.JSONDecodeError):
            time.sleep(0.005)
            continue
        signature = (action.get("session"), action.get("step"))
        if signature != last_action:
            observation = {
                "session": signature[0],
                "step": signature[1],
                "state": 0,
                "episode_seconds": float(signature[1]),
                "goal_radius_cm": 500.0,
                "pos": [1.0, 2.0, 3.0],
                "vel": [0.0, 0.0, 0.0],
                "yaw": 0.0,
                "step_duration_seconds": 0.1,
                "obs": [0.0] * 14,
                "reward": 0.25,
                "terminated": signature[1] == 2,
                "truncated": False,
            }
            temporary_path = observation_path.with_name("observation.json.tmp")
            try:
                temporary_path.write_text(json.dumps(observation), encoding="utf-8")
                temporary_path.replace(observation_path)
            except PermissionError:
                time.sleep(0.005)
                continue
            last_action = signature
        time.sleep(0.005)


def test_unreal_bridge_exchanges_session_scoped_actions_and_observations(tmp_path):
    stopped = threading.Event()
    peer = threading.Thread(target=_run_fake_unreal, args=(tmp_path, stopped), daemon=True)
    peer.start()
    bridge = UnrealAgentBridge(tmp_path, timeout_seconds=5.0, poll_interval_seconds=0.005)

    try:
        reset = bridge.reset(seed=42)
        assert json.loads(bridge.action_path.read_text(encoding="utf-8"))["scenario_seed"] == 42
        assert reset.step == 0
        assert reset.session == bridge.session
        assert reset.step_duration_seconds == 0.1

        first = bridge.step(100.0, 0.0, 0.0, 10.0)
        assert first.step == 1
        assert first.position == (1.0, 2.0, 3.0)
        assert first.values == (0.0,) * 14
        assert first.reward == 0.25
        assert not first.done

        terminal = bridge.step(0.0, 0.0, 0.0)
        assert terminal.done
        with pytest.raises(RuntimeError, match="reset the Unreal bridge"):
            bridge.step(0.0, 0.0, 0.0)
    finally:
        stopped.set()
        peer.join(timeout=1.0)


def test_unreal_bridge_rejects_unsafe_commands_before_writing(tmp_path):
    bridge = UnrealAgentBridge(tmp_path)
    stopped = threading.Event()
    peer = threading.Thread(target=_run_fake_unreal, args=(tmp_path, stopped), daemon=True)
    peer.start()
    try:
        bridge.reset()
        reset_action = bridge.action_path.read_text(encoding="utf-8")
        with pytest.raises(ValueError, match="velocity magnitude"):
            bridge.step(3000.0, 1.0, 0.0)
        with pytest.raises(ValueError, match="yaw rate"):
            bridge.step(0.0, 0.0, 0.0, 121.0)
        assert bridge.action_path.read_text(encoding="utf-8") == reset_action
    finally:
        stopped.set()
        peer.join(timeout=1.0)


@pytest.mark.parametrize("seed", [-1, 2_147_483_648, True, 1.5])
def test_unreal_bridge_rejects_invalid_scenario_seed(tmp_path, seed):
    with pytest.raises(ValueError, match="scenario seed"):
        UnrealAgentBridge(tmp_path).reset(seed=seed)
