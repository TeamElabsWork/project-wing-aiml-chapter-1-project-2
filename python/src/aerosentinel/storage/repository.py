"""Persistence contracts and repositories for local and PostgreSQL deployments."""
from __future__ import annotations

import json
import os
import sqlite3
import threading
from collections import defaultdict
from pathlib import Path
from typing import Protocol

from aerosentinel_schemas import Alert, Observation, RiskScore


class Repository(Protocol):
    def regions(self) -> list[str]: ...
    def zones(self, region_id: str) -> list[str]: ...
    def add_observations(self, obs: list[Observation]) -> None: ...
    def observations(self, zone_id: str, *, sensor: str | None = None) -> list[Observation]: ...
    def observations_for_region(
        self, region_id: str, *, zone_id: str | None = None,
        sensor: str | None = None, patrol_id: str | None = None, limit: int = 100,
    ) -> list[Observation]: ...
    def add_risk(self, risk: RiskScore) -> None: ...
    def latest_risk(self, region_id: str) -> list[RiskScore]: ...
    def upsert_alert(self, alert: Alert) -> None: ...
    def open_alert_by_key(self, dedupe_key: str) -> Alert | None: ...
    def alerts(self, region_id: str) -> list[Alert]: ...


class InMemoryRepository:
    """Thread-safe, deterministic repository for tests and ephemeral simulations."""

    def __init__(self) -> None:
        self._obs: dict[str, dict[tuple[str, str], Observation]] = defaultdict(dict)
        self._risk: dict[tuple[str, str], RiskScore] = {}
        self._alerts: dict[str, Alert] = {}
        self._lock = threading.RLock()

    def regions(self) -> list[str]:
        with self._lock:
            ids = {o.region_id for rows in self._obs.values() for o in rows.values()}
            ids.update(r.region_id for r in self._risk.values())
            ids.update(a.region_id for a in self._alerts.values())
            return sorted(ids)

    def zones(self, region_id: str) -> list[str]:
        with self._lock:
            ids = {o.zone_id for rows in self._obs.values() for o in rows.values()
                   if o.region_id == region_id}
            ids.update(r.zone_id for r in self._risk.values() if r.region_id == region_id)
            ids.update(a.zone_id for a in self._alerts.values() if a.region_id == region_id)
            return sorted(ids)

    def add_observations(self, obs: list[Observation]) -> None:
        with self._lock:
            for item in obs:
                key = item.id, item.timestamp.isoformat()
                for rows in self._obs.values():
                    rows.pop(key, None)
                self._obs[item.zone_id][key] = item

    def observations(self, zone_id: str, *, sensor: str | None = None) -> list[Observation]:
        with self._lock:
            rows = list(self._obs[zone_id].values())
        return sorted(
            (o for o in rows if sensor is None or o.sensor == sensor),
            key=lambda o: o.timestamp,
        )

    def observations_for_region(
        self, region_id: str, *, zone_id: str | None = None,
        sensor: str | None = None, patrol_id: str | None = None, limit: int = 100,
    ) -> list[Observation]:
        with self._lock:
            rows = [o for values in self._obs.values() for o in values.values()
                    if o.region_id == region_id
                    and (zone_id is None or o.zone_id == zone_id)
                    and (sensor is None or o.sensor == sensor)
                    and (patrol_id is None or o.patrol_id == patrol_id)]
        return sorted(rows, key=lambda o: o.timestamp, reverse=True)[:limit]

    def add_risk(self, risk: RiskScore) -> None:
        key = risk.zone_id, risk.hazard.value
        with self._lock:
            current = self._risk.get(key)
            if current is None or risk.timestamp >= current.timestamp:
                self._risk[key] = risk

    def latest_risk(self, region_id: str) -> list[RiskScore]:
        with self._lock:
            return sorted(
                (r for r in self._risk.values() if r.region_id == region_id),
                key=lambda r: (r.zone_id, r.hazard.value),
            )

    def upsert_alert(self, alert: Alert) -> None:
        with self._lock:
            self._alerts[alert.id] = alert

    def open_alert_by_key(self, dedupe_key: str) -> Alert | None:
        with self._lock:
            matches = [
                a for a in self._alerts.values()
                if a.dedupe_key == dedupe_key and a.status != "resolved"
            ]
        return max(matches, key=lambda alert: alert.updated_at, default=None)

    def alerts(self, region_id: str) -> list[Alert]:
        with self._lock:
            return sorted(
                (a for a in self._alerts.values() if a.region_id == region_id),
                key=lambda a: a.updated_at,
                reverse=True,
            )


class SQLiteRepository:
    """Persistent, dependency-free repository for a single-machine simulation."""

    def __init__(self, database_path: str | Path | None = None) -> None:
        configured_path = database_path or os.getenv("AEROSENTINEL_DB_PATH")
        self.database_path = Path(configured_path).expanduser() if configured_path else (
            Path.home() / ".aerosentinel" / "aerosentinel.sqlite3"
        )
        if str(self.database_path) != ":memory:":
            self.database_path.parent.mkdir(parents=True, exist_ok=True)
            connect_path = str(self.database_path)
        else:
            connect_path = ":memory:"
        self._lock = threading.RLock()
        self._connection = sqlite3.connect(
            connect_path, check_same_thread=False, timeout=30, isolation_level="DEFERRED",
        )
        self._connection.row_factory = sqlite3.Row
        self._connection.execute("PRAGMA foreign_keys = ON")
        self._connection.execute("PRAGMA busy_timeout = 30000")
        if connect_path != ":memory:":
            self._connection.execute("PRAGMA journal_mode = WAL")
        self._initialize()

    def _initialize(self) -> None:
        self._connection.executescript(
            """
            CREATE TABLE IF NOT EXISTS observations (
                id TEXT NOT NULL,
                region_id TEXT NOT NULL,
                zone_id TEXT NOT NULL,
                patrol_id TEXT NOT NULL,
                sensor TEXT NOT NULL,
                ts TEXT NOT NULL,
                lat REAL NOT NULL,
                lon REAL NOT NULL,
                alt_m REAL NOT NULL,
                image_uri TEXT,
                readings TEXT NOT NULL,
                PRIMARY KEY (id, ts)
            );
            CREATE INDEX IF NOT EXISTS observations_region_zone_ts
                ON observations (region_id, zone_id, ts DESC);
            CREATE TABLE IF NOT EXISTS risk_scores (
                zone_id TEXT NOT NULL,
                hazard TEXT NOT NULL,
                ts TEXT NOT NULL,
                region_id TEXT NOT NULL,
                payload TEXT NOT NULL,
                PRIMARY KEY (zone_id, hazard, ts)
            );
            CREATE INDEX IF NOT EXISTS risk_scores_region_ts
                ON risk_scores (region_id, ts DESC);
            CREATE TABLE IF NOT EXISTS alerts (
                id TEXT PRIMARY KEY,
                region_id TEXT NOT NULL,
                zone_id TEXT NOT NULL,
                dedupe_key TEXT NOT NULL,
                status TEXT NOT NULL,
                updated_at TEXT NOT NULL,
                payload TEXT NOT NULL
            );
            CREATE INDEX IF NOT EXISTS alerts_region_updated
                ON alerts (region_id, updated_at DESC);
            CREATE INDEX IF NOT EXISTS alerts_dedupe_status
                ON alerts (dedupe_key, status, updated_at DESC);
            """
        )

    def close(self) -> None:
        with self._lock:
            self._connection.close()

    def _rows(self, query: str, params: tuple[object, ...] = ()) -> list[sqlite3.Row]:
        with self._lock:
            return self._connection.execute(query, params).fetchall()

    def regions(self) -> list[str]:
        rows = self._rows(
            """
            SELECT region_id FROM observations
            UNION SELECT region_id FROM risk_scores
            UNION SELECT region_id FROM alerts
            ORDER BY region_id
            """
        )
        return [row["region_id"] for row in rows]

    def zones(self, region_id: str) -> list[str]:
        rows = self._rows(
            """
            SELECT zone_id FROM observations WHERE region_id = ?
            UNION SELECT zone_id FROM risk_scores WHERE region_id = ?
            UNION SELECT zone_id FROM alerts WHERE region_id = ?
            ORDER BY zone_id
            """,
            (region_id, region_id, region_id),
        )
        return [row["zone_id"] for row in rows]

    def add_observations(self, obs: list[Observation]) -> None:
        if not obs:
            return
        rows = [
            (
                item.id, item.region_id, item.zone_id, item.patrol_id, item.sensor.value,
                item.timestamp.isoformat(), item.position.lat, item.position.lon,
                item.position.alt_m, item.image_uri, json.dumps(item.readings),
            )
            for item in obs
        ]
        with self._lock:
            with self._connection:
                self._connection.executemany(
                    """
                    INSERT INTO observations
                    (id, region_id, zone_id, patrol_id, sensor, ts, lat, lon, alt_m, image_uri, readings)
                    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                    ON CONFLICT (id, ts) DO UPDATE SET
                        region_id = excluded.region_id, zone_id = excluded.zone_id,
                        patrol_id = excluded.patrol_id, sensor = excluded.sensor,
                        lat = excluded.lat, lon = excluded.lon, alt_m = excluded.alt_m,
                        image_uri = excluded.image_uri, readings = excluded.readings
                    """,
                    rows,
                )

    @staticmethod
    def _observation(row: sqlite3.Row) -> Observation:
        return Observation.model_validate({
            "id": row["id"],
            "region_id": row["region_id"],
            "zone_id": row["zone_id"],
            "patrol_id": row["patrol_id"],
            "sensor": row["sensor"],
            "timestamp": row["ts"],
            "position": {"lat": row["lat"], "lon": row["lon"], "alt_m": row["alt_m"]},
            "image_uri": row["image_uri"],
            "readings": json.loads(row["readings"]),
        })

    def observations(self, zone_id: str, *, sensor: str | None = None) -> list[Observation]:
        query = "SELECT * FROM observations WHERE zone_id = ?"
        params: list[object] = [zone_id]
        if sensor is not None:
            query += " AND sensor = ?"
            params.append(getattr(sensor, "value", sensor))
        query += " ORDER BY ts"
        return [self._observation(row) for row in self._rows(query, tuple(params))]

    def observations_for_region(
        self, region_id: str, *, zone_id: str | None = None,
        sensor: str | None = None, patrol_id: str | None = None, limit: int = 100,
    ) -> list[Observation]:
        query = "SELECT * FROM observations WHERE region_id = ?"
        params: list[object] = [region_id]
        if zone_id is not None:
            query += " AND zone_id = ?"
            params.append(zone_id)
        if sensor is not None:
            query += " AND sensor = ?"
            params.append(getattr(sensor, "value", sensor))
        if patrol_id is not None:
            query += " AND patrol_id = ?"
            params.append(patrol_id)
        query += " ORDER BY ts DESC LIMIT ?"
        params.append(limit)
        return [self._observation(row) for row in self._rows(query, tuple(params))]

    def add_risk(self, risk: RiskScore) -> None:
        with self._lock:
            with self._connection:
                self._connection.execute(
                    """
                    INSERT INTO risk_scores (zone_id, hazard, ts, region_id, payload)
                    VALUES (?, ?, ?, ?, ?)
                    ON CONFLICT (zone_id, hazard, ts) DO UPDATE SET
                        region_id = excluded.region_id, payload = excluded.payload
                    """,
                    (
                        risk.zone_id, risk.hazard.value, risk.timestamp.isoformat(),
                        risk.region_id, risk.model_dump_json(),
                    ),
                )

    def latest_risk(self, region_id: str) -> list[RiskScore]:
        rows = self._rows(
            """
            SELECT payload FROM (
                SELECT payload, zone_id, hazard, ROW_NUMBER() OVER (
                    PARTITION BY zone_id, hazard ORDER BY ts DESC
                ) AS rank
                FROM risk_scores WHERE region_id = ?
            ) WHERE rank = 1
            ORDER BY zone_id, hazard
            """,
            (region_id,),
        )
        return [RiskScore.model_validate(json.loads(row["payload"])) for row in rows]

    def upsert_alert(self, alert: Alert) -> None:
        with self._lock:
            with self._connection:
                self._connection.execute(
                    """
                    INSERT INTO alerts (id, region_id, zone_id, dedupe_key, status, updated_at, payload)
                    VALUES (?, ?, ?, ?, ?, ?, ?)
                    ON CONFLICT (id) DO UPDATE SET
                        region_id = excluded.region_id, zone_id = excluded.zone_id,
                        dedupe_key = excluded.dedupe_key, status = excluded.status,
                        updated_at = excluded.updated_at, payload = excluded.payload
                    """,
                    (
                        alert.id, alert.region_id, alert.zone_id, alert.dedupe_key,
                        alert.status.value, alert.updated_at.isoformat(), alert.model_dump_json(),
                    ),
                )

    def open_alert_by_key(self, dedupe_key: str) -> Alert | None:
        rows = self._rows(
            """
            SELECT payload FROM alerts
            WHERE dedupe_key = ? AND status != 'resolved'
            ORDER BY updated_at DESC LIMIT 1
            """,
            (dedupe_key,),
        )
        return Alert.model_validate(json.loads(rows[0]["payload"])) if rows else None

    def alerts(self, region_id: str) -> list[Alert]:
        rows = self._rows(
            "SELECT payload FROM alerts WHERE region_id = ? ORDER BY updated_at DESC",
            (region_id,),
        )
        return [Alert.model_validate(json.loads(row["payload"])) for row in rows]


class PostgresRepository:
    """Synchronous psycopg repository for deployments using the compose database."""

    def __init__(self, database_url: str | None = None) -> None:
        self.database_url = database_url or os.getenv(
            "DATABASE_URL",
            "postgresql://postgres:aerosentinel@localhost:5432/aerosentinel",
        )

    def _connect(self):
        try:
            import psycopg
        except ImportError as exc:
            raise RuntimeError("Install the aerosentinel package dependencies to use PostgreSQL") from exc
        return psycopg.connect(self.database_url)

    def close(self) -> None:
        """No-op: each call opens and closes its own connection."""

    def regions(self) -> list[str]:
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    SELECT region_id FROM observations
                    UNION SELECT payload->>'region_id' FROM risk_scores
                    UNION SELECT payload->>'region_id' FROM alerts
                    ORDER BY region_id
                    """
                )
                return [row[0] for row in cur.fetchall()]

    def zones(self, region_id: str) -> list[str]:
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    SELECT zone_id FROM observations WHERE region_id = %s
                    UNION SELECT zone_id FROM risk_scores WHERE payload->>'region_id' = %s
                    UNION SELECT payload->>'zone_id' FROM alerts WHERE payload->>'region_id' = %s
                    ORDER BY zone_id
                    """,
                    (region_id, region_id, region_id),
                )
                return [row[0] for row in cur.fetchall()]

    def add_observations(self, obs: list[Observation]) -> None:
        if not obs:
            return
        from psycopg.types.json import Jsonb

        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.executemany(
                    """
                    INSERT INTO observations
                      (id, region_id, zone_id, patrol_id, sensor, ts, position, image_uri, readings)
                    VALUES
                      (%s, %s, %s, %s, %s, %s,
                       ST_SetSRID(ST_MakePoint(%s, %s, %s), 4326)::geography,
                       %s, %s)
                    ON CONFLICT (id, ts) DO UPDATE SET
                      region_id = EXCLUDED.region_id, zone_id = EXCLUDED.zone_id,
                      patrol_id = EXCLUDED.patrol_id, sensor = EXCLUDED.sensor,
                      position = EXCLUDED.position, image_uri = EXCLUDED.image_uri,
                      readings = EXCLUDED.readings
                    """,
                    [
                        (
                            o.id, o.region_id, o.zone_id, o.patrol_id, o.sensor.value,
                            o.timestamp, o.position.lon, o.position.lat, o.position.alt_m,
                            o.image_uri, Jsonb(o.readings),
                        )
                        for o in obs
                    ],
                )

    @staticmethod
    def _observation(row) -> Observation:
        return Observation.model_validate({
            "id": row[0],
            "region_id": row[1],
            "zone_id": row[2],
            "patrol_id": row[3],
            "sensor": row[4],
            "timestamp": row[5],
            "position": {"lat": row[6], "lon": row[7], "alt_m": row[8] or 0.0},
            "image_uri": row[9],
            "readings": row[10] or {},
        })

    def observations(self, zone_id: str, *, sensor: str | None = None) -> list[Observation]:
        where = "zone_id = %s"
        params: list[object] = [zone_id]
        if sensor is not None:
            where += " AND sensor = %s"
            params.append(getattr(sensor, "value", sensor))
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    f"""
                    SELECT id, region_id, zone_id, patrol_id, sensor, ts,
                           ST_Y(position::geometry), ST_X(position::geometry),
                           ST_Z(position::geometry), image_uri, readings
                    FROM observations WHERE {where} ORDER BY ts
                    """,
                    params,
                )
                rows = cur.fetchall()
        return [self._observation(row) for row in rows]

    def observations_for_region(
        self, region_id: str, *, zone_id: str | None = None,
        sensor: str | None = None, patrol_id: str | None = None, limit: int = 100,
    ) -> list[Observation]:
        where = ["region_id = %s"]
        params: list[object] = [region_id]
        if zone_id is not None:
            where.append("zone_id = %s")
            params.append(zone_id)
        if sensor is not None:
            where.append("sensor = %s")
            params.append(getattr(sensor, "value", sensor))
        if patrol_id is not None:
            where.append("patrol_id = %s")
            params.append(patrol_id)
        params.append(limit)
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    f"""
                    SELECT id, region_id, zone_id, patrol_id, sensor, ts,
                           ST_Y(position::geometry), ST_X(position::geometry),
                           ST_Z(position::geometry), image_uri, readings
                    FROM observations WHERE {" AND ".join(where)}
                    ORDER BY ts DESC LIMIT %s
                    """,
                    params,
                )
                rows = cur.fetchall()
        return [self._observation(row) for row in rows]

    def add_risk(self, risk: RiskScore) -> None:
        from psycopg.types.json import Jsonb

        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    INSERT INTO risk_scores (zone_id, hazard, ts, payload)
                    VALUES (%s, %s, %s, %s)
                    ON CONFLICT (zone_id, hazard, ts) DO UPDATE SET payload = EXCLUDED.payload
                    """,
                    (
                        risk.zone_id, risk.hazard.value, risk.timestamp,
                        Jsonb(risk.model_dump(mode="json")),
                    ),
                )

    def latest_risk(self, region_id: str) -> list[RiskScore]:
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    SELECT DISTINCT ON (zone_id, hazard) payload
                    FROM risk_scores
                    WHERE payload->>'region_id' = %s
                    ORDER BY zone_id, hazard, ts DESC
                    """,
                    (region_id,),
                )
                rows = cur.fetchall()
        return [
            RiskScore.model_validate(row[0] if isinstance(row[0], dict) else json.loads(row[0]))
            for row in rows
        ]

    def upsert_alert(self, alert: Alert) -> None:
        from psycopg.types.json import Jsonb

        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    INSERT INTO alerts (id, dedupe_key, status, updated_at, payload)
                    VALUES (%s, %s, %s, %s, %s)
                    ON CONFLICT (id) DO UPDATE SET
                      dedupe_key = EXCLUDED.dedupe_key, status = EXCLUDED.status,
                      updated_at = EXCLUDED.updated_at, payload = EXCLUDED.payload
                    """,
                    (
                        alert.id, alert.dedupe_key, alert.status.value,
                        alert.updated_at, Jsonb(alert.model_dump(mode="json")),
                    ),
                )

    def open_alert_by_key(self, dedupe_key: str) -> Alert | None:
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    """
                    SELECT payload FROM alerts
                    WHERE dedupe_key = %s AND status != 'resolved'
                    ORDER BY updated_at DESC LIMIT 1
                    """,
                    (dedupe_key,),
                )
                row = cur.fetchone()
        if not row:
            return None
        payload = row[0] if isinstance(row[0], dict) else json.loads(row[0])
        return Alert.model_validate(payload)

    def alerts(self, region_id: str) -> list[Alert]:
        with self._connect() as conn:
            with conn.cursor() as cur:
                cur.execute(
                    "SELECT payload FROM alerts WHERE payload->>'region_id' = %s ORDER BY updated_at DESC",
                    (region_id,),
                )
                rows = cur.fetchall()
        return [
            Alert.model_validate(row[0] if isinstance(row[0], dict) else json.loads(row[0]))
            for row in rows
        ]
