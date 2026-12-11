"""Compatibility import for the repository's canonical Gymnasium Unreal environment.

Run training and evaluation from the repository Python environment. The Unreal bridge contract,
observation layout, action scaling, and episode handling live in
``aerosentinel.autonomy.rl_env``.
"""
from __future__ import annotations

import sys
from pathlib import Path

PROJECT_DIR = Path(__file__).resolve().parents[2]
REPOSITORY_ROOT = PROJECT_DIR.parents[1]

for source in (
    REPOSITORY_ROOT / "python" / "src",
    REPOSITORY_ROOT / "packages" / "schemas" / "src",
):
    source_text = str(source)
    if source.is_dir() and source_text not in sys.path:
        sys.path.insert(0, source_text)


def _load_environment():
    from aerosentinel.autonomy.rl_env import UnrealDroneEnv

    return UnrealDroneEnv


class AeroEnv(_load_environment()):
    """Compatibility name delegating to the canonical Gymnasium environment."""

    def __init__(
        self,
        project_dir: str | Path | None = None,
        timeout_seconds: float = 5.0,
        poll_seconds: float = 0.02,
        **kwargs,
    ) -> None:
        project = Path(project_dir) if project_dir is not None else PROJECT_DIR
        super().__init__(
            project / "Simulation" / "AgentBridge",
            bridge_timeout_seconds=timeout_seconds,
            bridge_poll_interval_seconds=poll_seconds,
            **kwargs,
        )
