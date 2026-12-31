"""Gymnasium environment for simulation-only Unreal drone control."""
from __future__ import annotations

import math
from pathlib import Path
from typing import Any

import gymnasium as gym
import numpy as np
from gymnasium import spaces

from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge, UnrealAgentObservation

_OBSERVATION_SCALE = np.asarray(
    [
        80_000.0,
        80_000.0,
        40_000.0,
        3_000.0,
        3_000.0,
        3_000.0,
        180.0,
        40_000.0,
        1.0,
        80_000.0,
        80_000.0,
        40_000.0,
        50.0,
        1_000.0,
        45.0,
        45.0,
        120.0,
        15.0,
        15.0,
        50.0,
        50.0,
    ],
    dtype=np.float32,
)
_OBSERVATION_CLIP = 10.0
SIMULATOR_VALUES = len(_OBSERVATION_SCALE)
OBSERVATION_SIZE = SIMULATOR_VALUES + 4
# Horizontal pairs Unreal reports along the world's axes: position, velocity, goal and wind.
_WORLD_PAIRS = ((0, 1), (3, 4), (9, 10), (17, 18))


class UnrealDroneEnv(gym.Env[np.ndarray, np.ndarray]):
    """Control one running Unreal PIE session through its sequenced file bridge.

    The action is a normalized heading-frame velocity setpoint (forward, right, up) plus yaw
    rate; the simulated autopilot, thrust limits and wind decide how closely it is followed.
    The observation is Unreal's 21 proprioceptive and sensor values, normalized, with horizontal
    vectors turned into the same heading frame as the action. Four more values give the direction to
    the goal and the logarithm of its distance, which stay readable from 400 m down to the last few.
    This environment is for Unreal simulation training only, not hardware or flight use.
    """

    metadata: dict[str, Any] = {"render_modes": []}

    def __init__(
        self,
        bridge_directory: str | Path,
        *,
        bridge_timeout_seconds: float = 5.0,
        bridge_poll_interval_seconds: float = 0.005,
        max_speed_cm_s: float = 3_000.0,
        max_yaw_rate_deg_s: float = 120.0,
        bridge_port: int | None = None,
    ) -> None:
        super().__init__()
        self.max_speed_cm_s = max_speed_cm_s
        self.max_yaw_rate_deg_s = max_yaw_rate_deg_s
        self.bridge = UnrealAgentBridge(
            bridge_directory,
            timeout_seconds=bridge_timeout_seconds,
            poll_interval_seconds=bridge_poll_interval_seconds,
            max_speed_cm_s=max_speed_cm_s,
            max_yaw_rate_deg_s=max_yaw_rate_deg_s,
            port=bridge_port,
        )
        self.action_space = spaces.Box(low=-1.0, high=1.0, shape=(4,), dtype=np.float32)
        self.observation_space = spaces.Box(
            low=-_OBSERVATION_CLIP,
            high=_OBSERVATION_CLIP,
            shape=(OBSERVATION_SIZE,),
            dtype=np.float32,
        )
        self._episode_done = True
        self._scenario_seed: int | None = None

    def reset(
        self,
        *,
        seed: int | None = None,
        options: dict[str, Any] | None = None,
    ) -> tuple[np.ndarray, dict[str, Any]]:
        if seed is not None and (
            not isinstance(seed, int) or isinstance(seed, bool) or seed < 0
        ):
            raise ValueError("seed must be a non-negative integer")
        super().reset(seed=seed)
        if options:
            raise ValueError("UnrealDroneEnv does not support reset options")
        scenario_seed = (
            int(seed % 2_147_483_647)
            if seed is not None
            else int(self.np_random.integers(0, 2_147_483_647))
        )
        try:
            observation = self.bridge.reset(seed=scenario_seed)
            policy_observation = self._to_policy_observation(observation)
            info = self._info(observation, scenario_seed)
        except (OSError, TimeoutError, ValueError, RuntimeError):
            self._episode_done = True
            raise
        self._scenario_seed = scenario_seed
        self._episode_done = False
        return policy_observation, info

    def step(
        self,
        action: np.ndarray,
    ) -> tuple[np.ndarray, float, bool, bool, dict[str, Any]]:
        if self._episode_done:
            raise RuntimeError("reset the Unreal environment before stepping")
        command = np.asarray(action, dtype=np.float32)
        if command.shape != (4,) or not np.isfinite(command).all():
            raise ValueError("action must contain four finite values")
        command = np.clip(command, -1.0, 1.0)
        velocity = command[:3].astype(np.float64) * self.max_speed_cm_s
        speed = math.sqrt(sum(float(component) * float(component) for component in velocity))
        if speed > self.max_speed_cm_s:
            # Leave a tiny margin for the bridge's independent floating-point norm check.
            velocity *= self.max_speed_cm_s * (1.0 - 1e-12) / speed

        try:
            observation = self.bridge.step(
                float(velocity[0]),
                float(velocity[1]),
                float(velocity[2]),
                float(command[3] * self.max_yaw_rate_deg_s),
            )
            policy_observation = self._to_policy_observation(observation)
            info = self._info(observation, self._scenario_seed)
        except (OSError, TimeoutError, ValueError, RuntimeError):
            self._episode_done = True
            raise
        self._episode_done = observation.done
        return (
            policy_observation,
            float(observation.reward),
            observation.terminated,
            observation.truncated,
            info,
        )

    def close(self) -> None:
        try:
            if not self._episode_done and not self.bridge.done:
                self.bridge.stop()
        finally:
            self._episode_done = True
            self.bridge.close()

    @staticmethod
    def _to_policy_observation(observation: UnrealAgentObservation) -> np.ndarray:
        values = np.array(observation.values, dtype=np.float64)
        if values.shape != (SIMULATOR_VALUES,) or not np.isfinite(values).all():
            raise ValueError(f"Unreal policy observation must contain {SIMULATOR_VALUES} finite values")
        yaw = math.radians(values[6])
        cosine, sine = math.cos(yaw), math.sin(yaw)
        for x, y in _WORLD_PAIRS:
            values[x], values[y] = (
                cosine * values[x] + sine * values[y],
                cosine * values[y] - sine * values[x],
            )
        goal = values[9:12]
        distance_cm = float(np.linalg.norm(goal))
        policy_values = np.concatenate(
            (values / _OBSERVATION_SCALE, goal / max(distance_cm, 1.0), [math.log1p(distance_cm / 100.0) / 6.0])
        )
        return np.clip(policy_values, -_OBSERVATION_CLIP, _OBSERVATION_CLIP).astype(np.float32)

    @staticmethod
    def _info(
        observation: UnrealAgentObservation,
        scenario_seed: int | None = None,
    ) -> dict[str, Any]:
        goal_distance = float(np.linalg.norm(observation.values[9:12]))
        info: dict[str, Any] = {
            "state": observation.state,
            "episode_seconds": observation.episode_seconds,
            "step_duration_seconds": observation.step_duration_seconds,
            "goal_distance_cm": goal_distance,
            "crashed": observation.crashed,
            "is_success": observation.terminated and goal_distance <= observation.goal_radius_cm,
        }
        if scenario_seed is not None:
            info["scenario_seed"] = scenario_seed
        return info
