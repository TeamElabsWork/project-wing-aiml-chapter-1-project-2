import json
import socket
import threading
import time

import pytest
from aerosentinel.autonomy import unreal_bridge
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


def test_a_living_world_is_requested_and_its_state_is_passed_on(tmp_path, monkeypatch):
    bridge, sent = UnrealAgentBridge(tmp_path), {}

    def answer(action, _expires=None):
        sent.update(action)
        return unreal_bridge._parse_observation({
            "session": action["session"], "step": 0, "state": 0, "episode_seconds": 0.0, "goal_radius_cm": 500.0,
            "pos": [0.0] * 3, "vel": [0.0] * 3, "yaw": 0.0, "step_duration_seconds": 0.1, "obs": [0.0] * 21, "reward": 0.0,
            "terminated": False, "truncated": False, "sensors": {"pm25": 9.0}, "hazards": [], "plans": [], "survey": [],
        })

    monkeypatch.setattr(bridge, "_exchange", answer)
    observation = bridge.reset(seed=3, living=True, horizon_seconds=900.0, plan_seeds=(1, 20))
    assert (sent["living"], sent["horizon_seconds"], sent["plan_seeds"]) == (True, 900.0, [1, 20])
    assert observation.world == {"sensors": {"pm25": 9.0}, "hazards": []} and observation.plans == {"plans": [], "survey": []}
    sent.clear()
    bridge.reset(seed=3)
    assert "living" not in sent  # flight training keeps its fixed worlds


def test_other_drones_get_their_own_commands_and_report_their_own_state(tmp_path, monkeypatch):
    bridge, sent, launched = UnrealAgentBridge(tmp_path, free_flight=True), {}, 2

    def answer(action, _expires=None):
        sent.clear()
        sent.update(action)
        drone = {"state": 0, "episode_seconds": 0.0, "goal_radius_cm": 500.0, "vel": [0.0] * 3, "yaw": 0.0, "obs": [0.0] * 21,
                 "reward": 0.0, "terminated": False, "truncated": False, "crashed": False, "battery_pct": 90.0}
        return unreal_bridge._parse_observation({
            **drone, "session": action["session"], "step": action["step"], "step_duration_seconds": 0.1, "pos": [0.0] * 3,
            "sensors": {"pm25": 9.0}, "hazards": [{"id": "a"}],
            "fleet": [{**drone, "pos": [n, 0.0, 0.0], "crashed": n == 1, "sensors": {"pm25": n}} for n in range(1, launched + 1)],
        })

    monkeypatch.setattr(bridge, "_exchange", answer)
    first, second = bridge.reset(seed=3, living=True, drones=3).fleet
    assert sent["drones"] == 3 and (first.crashed, second.crashed) == (True, False)
    assert second.position == (2.0, 0.0, 0.0) and second.world == {"sensors": {"pm25": 2}, "hazards": [{"id": "a"}]}
    bridge.step(1.0, 0.0, 0.0, fleet=[(2.0, 0.0, 0.0, 0.0), (3.0, 0.0, 0.0, 5.0)])
    assert sent["fleet"] == [[2.0, 0.0, 0.0, 0.0], [3.0, 0.0, 0.0, 5.0]]
    assert not bridge.done  # another drone's crash does not end the episode
    with pytest.raises(ValueError, match="velocity magnitude"):
        bridge.step(0.0, 0.0, 0.0, fleet=[(9_000.0, 0.0, 0.0, 0.0)])
    with pytest.raises(ValueError, match="3 of the 5 drones"):
        bridge.reset(seed=3, living=True, drones=5)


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


def _socket_unreal(server, actions, replies):
    """Answers each action; ``replies`` may replace the bytes sent for a step or close the connection."""
    while True:
        try:
            connection, _ = server.accept()
        except OSError:
            return
        with connection, connection.makefile("rb") as lines:
            for line in lines:
                action = json.loads(line)
                actions.append(action)
                payload = {
                    "session": action["session"], "step": action["step"], "state": 0, "episode_seconds": 0.1,
                    "goal_radius_cm": 500.0, "pos": [0.0] * 3, "vel": [0.0] * 3, "yaw": 0.0,
                    "step_duration_seconds": 0.1, "obs": [0.0] * 21, "reward": 0.5,
                    "terminated": False, "truncated": False,
                }
                reply = replies.get(action["step"], lambda answer: [answer])(json.dumps(payload).encode() + b"\n")
                if reply is None:
                    break
                for part in reply:
                    connection.sendall(part)
                    time.sleep(0.01)


@pytest.fixture
def socket_unreal():
    server = socket.create_server(("127.0.0.1", 0))
    actions, replies = [], {}
    threading.Thread(target=_socket_unreal, args=(server, actions, replies), daemon=True).start()
    yield server.getsockname()[1], actions, replies
    server.close()


def test_socket_bridge_joins_split_answers_and_skips_other_steps(tmp_path, socket_unreal):
    port, actions, replies = socket_unreal
    replies[1] = lambda answer: [answer.replace(b'"step": 1', b'"step": 0') + answer[:40], answer[40:]]
    bridge = UnrealAgentBridge(tmp_path, port=port)

    assert bridge.reset(seed=7, new_run=True).step == 0
    assert bridge.step(100.0, 0.0, 0.0).step == 1
    bridge.close()

    assert actions[0]["scenario_seed"] == 7 and actions[0]["new_run"] is True
    assert actions[1]["vx"] == 100.0
    assert not list(tmp_path.iterdir()), "the socket needs no files"


def test_socket_bridge_reconnects_for_the_next_episode_after_losing_unreal(tmp_path, socket_unreal):
    port, _, replies = socket_unreal
    replies[1] = lambda answer: None
    bridge = UnrealAgentBridge(tmp_path, port=port, timeout_seconds=1.0)
    bridge.reset(seed=1)
    with pytest.raises(OSError):
        bridge.step(0.0, 0.0, 0.0)
    with pytest.raises(RuntimeError, match="reset"):
        bridge.step(0.0, 0.0, 0.0)

    replies.clear()
    bridge.reset(seed=2)
    assert bridge.step(0.0, 0.0, 0.0).step == 1
    bridge.close()


def test_socket_bridge_times_out_instead_of_waiting_forever(tmp_path, socket_unreal):
    port, _, replies = socket_unreal
    replies[0] = lambda answer: []
    bridge = UnrealAgentBridge(tmp_path, port=port, timeout_seconds=0.3)
    with pytest.raises(TimeoutError, match="did not answer"):
        bridge.reset(seed=1)
