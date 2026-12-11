"""D5 (delivery): alert resolution policy and external notification channels.

``NotifyingAlertEngine`` behaves exactly like ``AlertEngine`` and additionally tells the notifiers
when an alert is *created* or *escalated* (not on every repeat observation, which would spam).
``resolve_stale`` closes alerts that have not been refreshed for ``resolve_after`` and notifies
once. A failing channel never breaks alerting: errors are logged and the other channels still run.
"""
from __future__ import annotations

import json
import logging
import math
import urllib.request
from collections.abc import Callable, Sequence
from datetime import datetime, timedelta
from pathlib import Path
from typing import Protocol

from aerosentinel_schemas import Alert, AlertStatus, Severity, utcnow

from aerosentinel.intelligence.alerts import _ORDER, AlertEngine
from aerosentinel.storage.repository import Repository

log = logging.getLogger(__name__)
CREATED, ESCALATED, RESOLVED = "created", "escalated", "resolved"


class Notifier(Protocol):
    def notify(self, alert: Alert, event: str) -> None: ...


def _payload(alert: Alert, event: str) -> dict:
    return {"event": event, "alert": json.loads(alert.model_dump_json())}


class JsonlNotifier:
    """Append one JSON line per notification; a durable audit trail and easy to tail."""

    def __init__(self, path: str | Path) -> None:
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)

    def notify(self, alert: Alert, event: str) -> None:
        with self.path.open("a", encoding="utf-8") as f:
            f.write(json.dumps(_payload(alert, event)) + "\n")


class WebhookNotifier:
    """POST the alert as JSON. ``opener`` is injectable so tests never touch the network."""

    def __init__(self, url: str, *, timeout_s: float = 5.0, headers: dict[str, str] | None = None,
                 opener: Callable[..., object] = urllib.request.urlopen) -> None:
        if not url.startswith(("http://", "https://")):
            raise ValueError("webhook url must be http(s)")
        if not math.isfinite(timeout_s) or timeout_s <= 0:
            raise ValueError("timeout_s must be finite and positive")
        self.url, self.timeout_s, self.opener = url, timeout_s, opener
        self.headers = {"Content-Type": "application/json", **(headers or {})}

    def notify(self, alert: Alert, event: str) -> None:
        req = urllib.request.Request(self.url, json.dumps(_payload(alert, event)).encode(),
                                     headers=self.headers, method="POST")
        response = self.opener(req, timeout=self.timeout_s)
        close = getattr(response, "close", None)
        if callable(close):
            close()


class CallbackNotifier:
    def __init__(self, fn: Callable[[Alert, str], None]) -> None:
        self.fn = fn

    def notify(self, alert: Alert, event: str) -> None:
        self.fn(alert, event)


class NotifyingAlertEngine(AlertEngine):
    def __init__(self, repo: Repository, notifiers: Sequence[Notifier] = (), *,
                 min_severity: Severity = Severity.WARNING, resolve_after: timedelta = timedelta(hours=6),
                 risk_watch: float = 0.4, risk_warning: float = 0.7) -> None:
        super().__init__(repo, risk_watch, risk_warning)
        if resolve_after <= timedelta(0):
            raise ValueError("resolve_after must be positive")
        if (
            not math.isfinite(risk_watch)
            or not math.isfinite(risk_warning)
            or not 0 <= risk_watch <= risk_warning <= 1
        ):
            raise ValueError("risk thresholds must satisfy 0 <= risk_watch <= risk_warning <= 1")
        self.notifiers, self.min_severity, self.resolve_after = list(notifiers), min_severity, resolve_after

    def _send(self, alert: Alert, event: str) -> None:
        for n in self.notifiers:
            try:
                n.notify(alert, event)
            except Exception:  # noqa: BLE001 - one bad channel must not break alerting
                log.exception("notifier %s failed for alert %s", type(n).__name__, alert.id)

    def _upsert(self, region_id, zone_id, hazard, severity, *, verified, risk, message) -> Alert:
        before = self.repo.open_alert_by_key(f"{zone_id}:{hazard.value}")
        alert = super()._upsert(region_id, zone_id, hazard, severity, verified=verified, risk=risk,
                                message=message)
        if _ORDER.index(alert.severity) >= _ORDER.index(self.min_severity):
            if before is None:
                self._send(alert, CREATED)
            elif _ORDER.index(alert.severity) > _ORDER.index(before.severity):
                self._send(alert, ESCALATED)
        return alert

    def resolve_stale(self, region_id: str, now: datetime | None = None) -> list[Alert]:
        """Resolve alerts not refreshed within ``resolve_after``. Returns the alerts resolved."""
        now, resolved = now or utcnow(), []
        for a in self.repo.alerts(region_id):
            if a.status == AlertStatus.RESOLVED or now - a.updated_at < self.resolve_after:
                continue
            done = a.model_copy(update={"status": AlertStatus.RESOLVED, "updated_at": now})
            self.repo.upsert_alert(done)
            if _ORDER.index(done.severity) >= _ORDER.index(self.min_severity):
                self._send(done, RESOLVED)
            resolved.append(done)
        return resolved
