"""A3: validate incoming drone payloads, reject bad rows, load good ones."""
from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

from aerosentinel_schemas import Observation
from pydantic import ValidationError

from aerosentinel.storage.repository import Repository


@dataclass
class IngestReport:
    accepted: int = 0
    deferred: int = 0
    rejected: list[dict[str, int | str]] = field(default_factory=list)
    observations: list[Observation] = field(default_factory=list)


def ingest_observations(raw: list[Any], repo: Repository) -> IngestReport:
    """Validate rows independently and persist valid observations only."""
    report, good = IngestReport(), []
    for i, row in enumerate(raw):
        try:
            good.append(Observation.model_validate(row))
        except ValidationError as exc:
            errors = exc.errors()
            reason = "; ".join(
                f"{'.'.join(str(part) for part in error['loc']) or 'observation'}: "
                f"{error['msg']}"
                for error in errors
            )
            report.rejected.append({"index": i, "reason": reason})

    repo.add_observations(good)
    report.accepted = len(good)
    report.observations = good
    return report
