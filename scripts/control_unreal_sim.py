"""Send a short bounded action sequence to a running Unreal simulation."""
from __future__ import annotations

import argparse
import json
from dataclasses import asdict
from pathlib import Path

from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--bridge-directory",
        type=Path,
        default=Path("unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge"),
    )
    parser.add_argument("--steps", type=int, default=10)
    parser.add_argument("--vx", type=float, default=0.0, help="forward speed in cm/s")
    parser.add_argument("--vy", type=float, default=0.0, help="rightward speed in cm/s")
    parser.add_argument("--vz", type=float, default=0.0, help="upward speed in cm/s")
    parser.add_argument("--yaw-rate", type=float, default=0.0, help="yaw rate in degrees/s")
    args = parser.parse_args()
    if args.steps < 1:
        parser.error("--steps must be positive")

    bridge = UnrealAgentBridge(args.bridge_directory)
    try:
        observation = bridge.reset()
        print(json.dumps(asdict(observation)))
        for _ in range(args.steps):
            observation = bridge.step(args.vx, args.vy, args.vz, args.yaw_rate)
            print(json.dumps(asdict(observation)))
            if observation.done:
                break
        if not observation.done:
            observation = bridge.stop()
            print(json.dumps(asdict(observation)))
    except (OSError, RuntimeError, TimeoutError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
