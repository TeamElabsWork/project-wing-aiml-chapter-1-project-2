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
    ],
    dtype=np.float32,
)
_OBSERVATION_CLIP = 10.0


class UnrealDroneEnv(gym.Env[np.ndarray, np.ndarray]):
    """Control one running Unreal PIE session through its sequenced file bridge.

    The action is normalized body-frame velocity (forward, right, up) plus yaw rate.
    The observation is a normalized 14-value proprioceptive and sensor vector. This
    environment is for Unreal simulation training only, not hardware or flight use.
    """

    metadata: dict[str, Any] = {"render_modes": []}

    def __init__(
        self,
        bridge_directory: str | Path,
        *,
        bridge_timeout_seconds: float = 5.0,
        bridge_poll_interval_seconds: float = 0.02,
        max_speed_cm_s: float = 3_000.0,
        max_yaw_rate_deg_s: float = 120.0,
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
        )
        self.action_space = spaces.Box(low=-1.0, high=1.0, shape=(4,), dtype=np.float32)
        self.observation_space = spaces.Box(
            low=-_OBSERVATION_CLIP,
            high=_OBSERVATION_CLIP,
            shape=(14,),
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
        if not self._episode_done and not self.bridge.done:
            self.bridge.stop()
        self._episode_done = True

    @staticmethod
    def _to_policy_observation(observation: UnrealAgentObservation) -> np.ndarray:
        values = np.asarray(observation.values, dtype=np.float32)
        if values.shape != (14,) or not np.isfinite(values).all():
            raise ValueError("Unreal policy observation must contain 14 finite values")
        return np.clip(values / _OBSERVATION_SCALE, -_OBSERVATION_CLIP, _OBSERVATION_CLIP)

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
            "is_success": observation.terminated and goal_distance <= observation.goal_radius_cm,
        }
        if scenario_seed is not None:
            info["scenario_seed"] = scenario_seed
        return info
