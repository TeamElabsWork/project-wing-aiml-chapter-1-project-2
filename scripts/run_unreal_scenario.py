"""Load a Scenario Studio JSON export into an explicit local Unreal PIE session."""
from __future__ import annotations

import argparse
from pathlib import Path

from aerosentinel.autonomy.unreal_bridge import UnrealAgentBridge
from aerosentinel_schemas import new_id
from aerosentinel_schemas.experiments import ScenarioDefinition


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scenario", type=Path, help="Scenario Studio JSON export")
    parser.add_argument("--directory", type=Path, default=Path("unreal/AeroSentineal 5.8 - 5/Simulation/AgentBridge"))
    parser.add_argument("--run-id", default=new_id("unreal"))
    parser.add_argument("--step-seconds", type=float, default=0, help="Simulated seconds to advance under the local agent")
    args = parser.parse_args()
    if not 0 <= args.step_seconds <= 60:
        parser.error("--step-seconds must be 0–60")
    scenario = ScenarioDefinition.model_validate_json(args.scenario.read_bytes())
    bridge = UnrealAgentBridge(args.directory)
    observation = bridge.reset(scenario=scenario, run_id=args.run_id)
    print(f"Unreal applied {scenario.name!r} as {observation.scenario_run_id}")
    for warning in observation.unsupported_parameters:
        print(f"Unsupported: {warning}")
    try:
        while observation.episode_seconds + 1e-6 < args.step_seconds and not bridge.done:
            observation = bridge.step(0, 0, 0)
    finally:
        if not bridge.done:
            bridge.stop()
    print("Unreal control released. Native return and autoplay take over.")


if __name__ == "__main__":
    main()
