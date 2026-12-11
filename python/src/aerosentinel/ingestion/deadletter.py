"""A3: durable dead-letter queue with bounded exponential-backoff retry.

Two failure classes are kept apart because they need different handling:

* **Invalid rows** (schema validation failed) can never succeed on retry. They are
  *quarantined* for inspection and are never replayed automatically.
* **Storage failures** (the repository raised while persisting valid rows) are
  transient. Those rows are queued as *pending* and replayed with backoff until
  ``RetryPolicy.max_attempts`` is reached, after which they become *dead*.
"""
from __future__ import annotations

import json
import math
import sqlite3
import threading
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

from aerosentinel_schemas import Observation, utcnow
from pydantic import ValidationError

from aerosentinel.ingestion.pipeline import IngestReport
from aerosentinel.storage.repository import Repository

PENDING, DONE, QUARANTINED, DEAD = "pending", "done", "quarantined", "dead"


@dataclass(frozen=True)
class RetryPolicy:
    max_attempts: int = 5
    base_delay_s: float = 2.0
    max_delay_s: float = 300.0

    def __post_init__(self) -> None:
        if not isinstance(self.max_attempts, int) or isinstance(self.max_attempts, bool) or self.max_attempts < 1:
            raise ValueError("max_attempts must be at least 1")
        if (
            not math.isfinite(self.base_delay_s)
            or not math.isfinite(self.max_delay_s)
            or self.base_delay_s < 0
            or self.max_delay_s < self.base_delay_s
        ):
            raise ValueError("delays must satisfy 0 <= base_delay_s <= max_delay_s")

    def delay(self, attempts: int) -> timedelta:
        """Delay before the next attempt after ``attempts`` failed attempts (>= 1)."""
        exponent = max(0, attempts - 1)
        if self.base_delay_s == 0 or self.max_delay_s == 0:
            seconds = 0.0
        elif exponent >= math.ceil(math.log2(self.max_delay_s / self.base_delay_s)):
            seconds = self.max_delay_s
        else:
            seconds = min(self.max_delay_s, self.base_delay_s * 2**exponent)
        return timedelta(seconds=seconds)


@dataclass(frozen=True)
class DeadLetter:
    id: int
    source: str
    payload: Any
    reason: str
    status: str
    attempts: int
    next_attempt_at: datetime
    created_at: datetime


class DeadLetterQueue:
    """SQLite-backed queue. Pass ``":memory:"`` for tests or a file path for durability."""

    def __init__(self, path: str | Path = ":memory:", policy: RetryPolicy | None = None) -> None:
        self.policy = policy or RetryPolicy()
        if str(path) != ":memory:":
            Path(path).parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.RLock()
        self._db = sqlite3.connect(str(path), check_same_thread=False)
        self._db.row_factory = sqlite3.Row
        with self._db:
            self._db.execute(
                """CREATE TABLE IF NOT EXISTS dead_letters (
                    id INTEGER PRIMARY KEY AUTOINCREMENT, source TEXT NOT NULL, payload TEXT NOT NULL,
                    reason TEXT NOT NULL, status TEXT NOT NULL, attempts INTEGER NOT NULL DEFAULT 0,
                    next_attempt_at TEXT NOT NULL, created_at TEXT NOT NULL)"""
            )
            self._db.execute("CREATE INDEX IF NOT EXISTS dead_letters_due ON dead_letters (status, next_attempt_at)")

    def close(self) -> None:
        with self._lock:
            self._db.close()

    def add(self, payload: Any, reason: str, *, source: str = "ingest", status: str = PENDING,
            now: datetime | None = None) -> int:
        if status not in {PENDING, DONE, QUARANTINED, DEAD}:
            raise ValueError(f"unsupported dead-letter status: {status}")
        now = _utc(now or utcnow())
        with self._lock, self._db:
            cur = self._db.execute(
                "INSERT INTO dead_letters (source, payload, reason, status, attempts, next_attempt_at, created_at)"
                " VALUES (?, ?, ?, ?, 0, ?, ?)",
                (source, json.dumps(payload, allow_nan=False), reason, status, now.isoformat(), now.isoformat()),
            )
            return int(cur.lastrowid)

    @staticmethod
    def _row(row: sqlite3.Row) -> DeadLetter:
        return DeadLetter(row["id"], row["source"], json.loads(row["payload"]), row["reason"], row["status"],
                          row["attempts"], datetime.fromisoformat(row["next_attempt_at"]),
                          datetime.fromisoformat(row["created_at"]))

    def due(self, now: datetime | None = None, limit: int = 100) -> list[DeadLetter]:
        if limit < 1:
            raise ValueError("limit must be positive")
        now = _utc(now or utcnow())
        with self._lock:
            rows = self._db.execute(
                "SELECT * FROM dead_letters WHERE status = ? AND next_attempt_at <= ? ORDER BY id LIMIT ?",
                (PENDING, now.isoformat(), limit),
            ).fetchall()
        return [self._row(r) for r in rows]

    def list(self, status: str | None = None) -> list[DeadLetter]:
        with self._lock:
            rows = self._db.execute(
                "SELECT * FROM dead_letters" + (" WHERE status = ?" if status else "") + " ORDER BY id",
                (status,) if status else (),
            ).fetchall()
        return [self._row(r) for r in rows]

    def counts(self) -> dict[str, int]:
        with self._lock:
            rows = self._db.execute("SELECT status, COUNT(*) AS n FROM dead_letters GROUP BY status").fetchall()
        return {r["status"]: r["n"] for r in rows}

    def mark_done(self, letter_id: int) -> None:
        with self._lock, self._db:
            self._db.execute("UPDATE dead_letters SET status = ? WHERE id = ?", (DONE, letter_id))

    def mark_quarantined(self, letter_id: int, reason: str) -> None:
        with self._lock, self._db:
            self._db.execute(
                "UPDATE dead_letters SET status = ?, reason = ? WHERE id = ?",
                (QUARANTINED, reason, letter_id),
            )

    def mark_failed(self, letter: DeadLetter, reason: str, now: datetime | None = None) -> str:
        """Record a failed retry; returns the new status (pending with backoff, or dead)."""
        now = _utc(now or utcnow())
        attempts = letter.attempts + 1
        status = DEAD if attempts >= self.policy.max_attempts else PENDING
        with self._lock, self._db:
            self._db.execute(
                "UPDATE dead_letters SET attempts = ?, status = ?, reason = ?, next_attempt_at = ? WHERE id = ?",
                (attempts, status, reason, (now + self.policy.delay(attempts)).isoformat(), letter.id),
            )
        return status

    def requeue(self, letter_id: int, now: datetime | None = None) -> None:
        """Operator action: give a dead or quarantined letter a fresh set of attempts."""
        with self._lock, self._db:
            result = self._db.execute(
                "UPDATE dead_letters SET status = ?, attempts = 0, next_attempt_at = ? "
                "WHERE id = ? AND status IN (?, ?)",
                (PENDING, _utc(now or utcnow()).isoformat(), letter_id, DEAD, QUARANTINED),
            )
            if result.rowcount == 0:
                raise ValueError(f"dead letter {letter_id} is missing or not requeueable")


def _utc(value: datetime) -> datetime:
    if value.tzinfo is None:
        raise ValueError("dead-letter timestamps must be timezone-aware")
    return value.astimezone(timezone.utc)


def _reason(exc: ValidationError) -> str:
    return "; ".join(f"{'.'.join(str(p) for p in e['loc']) or 'observation'}: {e['msg']}" for e in exc.errors())


def ingest_with_dead_letter(raw: list[Any], repo: Repository, dlq: DeadLetterQueue, *,
                            source: str = "ingest", now: datetime | None = None) -> IngestReport:
    """Like ``ingest_observations`` but nothing is silently lost.

    Invalid rows are quarantined; if the repository fails, the valid rows are queued for retry.
    """
    report, good, good_payloads = IngestReport(), [], []
    for i, row in enumerate(raw):
        try:
            observation = Observation.model_validate(row)
            good.append(observation)
            good_payloads.append(observation.model_dump(mode="json"))
        except ValidationError as exc:
            reason = _reason(exc)
            report.rejected.append({"index": i, "reason": reason})
            dlq.add(row, reason, source=source, status=QUARANTINED, now=now)
    if good:
        try:
            repo.add_observations(good)
        except Exception as exc:  # noqa: BLE001 - any storage failure is retryable
            for row in good_payloads:
                dlq.add(row, f"storage failure: {exc}", source=source, now=now)
            report.deferred = len(good_payloads)
            return report
    report.accepted, report.observations = len(good), good
    return report


@dataclass
class ReplayReport:
    recovered: int = 0
    retried: int = 0
    dead: int = 0
    observations: list[Observation] = field(default_factory=list)


def replay_dead_letters(repo: Repository, dlq: DeadLetterQueue, *, now: datetime | None = None,
                        limit: int = 100) -> ReplayReport:
    """Retry due pending letters. Call periodically from a worker or on API startup."""
    report = ReplayReport()
    for letter in dlq.due(now, limit):
        try:
            observation = Observation.model_validate(letter.payload)
        except ValidationError as exc:
            dlq.mark_quarantined(letter.id, _reason(exc))
        else:
            try:
                repo.add_observations([observation])
            except Exception as exc:  # noqa: BLE001 - repository failures are queued for retry
                if dlq.mark_failed(letter, f"storage failure: {exc}", now) == DEAD:
                    report.dead += 1
                else:
                    report.retried += 1
            else:
                dlq.mark_done(letter.id)
                report.recovered += 1
                report.observations.append(observation)
    return report
