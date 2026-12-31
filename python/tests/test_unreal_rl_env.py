from __future__ import annotations

import math
from dataclasses import dataclass

import numpy as np
import pytest

pytest.importorskip("gymnasium")

from aerosentinel.autonomy import rl_env


@dataclass(frozen=True)
class _Observation:
    session: str
    step: int
    state: int
    episode_seconds: float
    goal_radius_cm: float
    position: tuple[float, float, float]
    velocity: tuple[float, float, float]
    yaw: float
    step_duration_seconds: float
    values: tuple[float, ...]
    reward: float
    terminated: bool
    truncated: bool
    crashed: bool = False

    @property
    def done(self) -> bool:
        return self.terminated or self.truncated


class _FakeBridge:
    def __init__(self, *_args, **_kwargs):
        self.seed = None
        self.command = None
        self.done = False

    def reset(self, *, seed=None):
        self.seed = seed
        self.done = False
        return _observation(step=0)

    def step(self, vx, vy, vz, yaw_rate):
        self.command = (vx, vy, vz, yaw_rate)
        self.done = True
        return _observation(step=1, values=_policy_values(0.0, 0.0, 0.0), terminated=True)

    def stop(self):
        self.done = True

    def close(self):
        pass


def _policy_values(goal_x: float, goal_y: float, goal_z: float) -> tuple[float, ...]:
    return (80_000.0, 0.0, 20_000.0, 0.0, 0.0, 0.0, 0.0, 20_000.0, 1.0,
            goal_x, goal_y, goal_z, 0.0, 0.0,
            9.0, 0.0, 0.0, 3.0, 0.0, 50.0, 25.0)


def _observation(
    *,
    step: int,
    values: tuple[float, ...] | None = None,
    terminated: bool = False,
) -> _Observation:
    return _Observation(
        session="test",
        step=step,
        state=0,
        episode_seconds=step / 10,
        goal_radius_cm=500.0,
        position=(0.0, 0.0, 0.0),
        velocity=(0.0, 0.0, 0.0),
        yaw=0.0,
        step_duration_seconds=0.1,
        values=values or _policy_values(40_000.0, 0.0, 0.0),
        reward=1.0,
        terminated=terminated,
        truncated=False,
    )


def test_unreal_rl_env_normalizes_observation_and_sends_bounded_seeded_action(monkeypatch, tmp_path):
    monkeypatch.setattr(rl_env, "UnrealAgentBridge", _FakeBridge)
    environment = rl_env.UnrealDroneEnv(tmp_path)

    observation, info = environment.reset(seed=17)
    assert observation.shape == (25,)
    assert observation[0] == 1.0
    assert observation[9] == 0.5
    assert np.allclose(observation[14:21], [0.2, 0.0, 0.0, 0.2, 0.0, 1.0, 0.5])
    assert info["scenario_seed"] == 17
    assert environment.bridge.seed == 17

    _, reward, terminated, truncated, info = environment.step(np.ones(4, dtype=np.float32))
    vx, vy, vz, yaw_rate = environment.bridge.command
    assert np.isclose(np.linalg.norm((vx, vy, vz)), 3_000.0)
    assert yaw_rate == 120.0
    assert reward == 1.0
    assert terminated and not truncated
    assert info["is_success"]
    assert info["scenario_seed"] == 17
    with pytest.raises(RuntimeError, match="reset the Unreal environment"):
        environment.step(np.zeros(4, dtype=np.float32))
    environment.close()


def test_unreal_rl_env_rounding_keeps_velocity_within_bridge_limit(monkeypatch, tmp_path):
    monkeypatch.setattr(rl_env, "UnrealAgentBridge", _FakeBridge)
    environment = rl_env.UnrealDroneEnv(tmp_path)
    environment.reset(seed=17)

    action = np.array([-0.57609075, 0.8475666, -0.12402079, 0.0], dtype=np.float32)
    environment.step(action)

    vx, vy, vz = environment.bridge.command[:3]
    bridge_speed = math.sqrt(vx * vx + vy * vy + vz * vz)
    assert bridge_speed <= environment.max_speed_cm_s


@pytest.mark.parametrize("seed", [-1, True, 1.5, "17"])
def test_unreal_rl_env_rejects_invalid_reset_seed(monkeypatch, tmp_path, seed):
    monkeypatch.setattr(rl_env, "UnrealAgentBridge", _FakeBridge)
    environment = rl_env.UnrealDroneEnv(tmp_path)

    with pytest.raises(ValueError, match="non-negative integer"):
        environment.reset(seed=seed)


def test_unreal_rl_env_invalid_reset_observation_requires_another_reset(monkeypatch, tmp_path):
    class InvalidResetBridge(_FakeBridge):
        def reset(self, *, seed=None):
            return _observation(step=0, values=(0.0,) * 14)

    monkeypatch.setattr(rl_env, "UnrealAgentBridge", InvalidResetBridge)
    environment = rl_env.UnrealDroneEnv(tmp_path)

    with pytest.raises(ValueError, match="21 finite values"):
        environment.reset(seed=1)
    with pytest.raises(RuntimeError, match="reset the Unreal environment"):
        environment.step(np.zeros(4, dtype=np.float32))


def test_unreal_rl_env_invalid_step_observation_ends_local_episode(monkeypatch, tmp_path):
    class InvalidStepBridge(_FakeBridge):
        def step(self, vx, vy, vz, yaw_rate):
            return _observation(step=1, values=(float("nan"),) * 21)

    monkeypatch.setattr(rl_env, "UnrealAgentBridge", InvalidStepBridge)
    environment = rl_env.UnrealDroneEnv(tmp_path)
    environment.reset(seed=1)

    with pytest.raises(ValueError, match="21 finite values"):
        environment.step(np.zeros(4, dtype=np.float32))
    with pytest.raises(RuntimeError, match="reset the Unreal environment"):
        environment.step(np.zeros(4, dtype=np.float32))


def test_observation_describes_the_goal_as_the_drone_would_have_to_fly_to_it():
    # Facing world +Y (yaw 90 degrees, Unreal's clockwise convention), a goal along +Y is straight ahead
    # and one along +X is to the left, which is negative "rightward".
    values = list(_policy_values(3_000.0, 40_000.0, 0.0))
    values[3:5] = [0.0, 1_500.0]
    values[6] = 90.0
    result = rl_env.UnrealDroneEnv._to_policy_observation(_observation(step=0, values=tuple(values)))

    assert np.allclose(result[9:11], [0.5, -3_000.0 / 80_000.0], atol=1e-6)
    assert np.allclose(result[3:5], [0.5, 0.0], atol=1e-6)
    assert np.isclose(np.linalg.norm(result[21:24]), 1.0)
    assert result[21] > 0.99
    assert np.isclose(result[24], math.log1p(math.hypot(30.0, 400.0)) / 6.0)
