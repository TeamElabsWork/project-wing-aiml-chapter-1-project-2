"""Tests for the A3 dead-letter queue, C2 battery health, C3 multi-region scheduling, C4 advanced
planning, C5 prioritisation, D2 segmentation and D5 notifications."""
from datetime import datetime, timedelta, timezone

import numpy as np
import pytest
from aerosentinel.autonomy.clock import SimClock
from aerosentinel.autonomy.dock import BatteryHealth, DockSimulator
from aerosentinel.autonomy.investigation import InvestigationController
from aerosentinel.autonomy.investigation_planning import (
    Candidate,
    Costing,
    investigate_many,
    next_target,
    prioritize,
    replan_remaining,
)
from aerosentinel.autonomy.mock_drone import MockDrone
from aerosentinel.autonomy.planner import plan_patrol
from aerosentinel.autonomy.planner_advanced import (
    NoFlightZone,
    Wind,
    _segment_distance_m,
    plan_patrol_advanced,
)
from aerosentinel.autonomy.scheduler import MissionScheduler
from aerosentinel.autonomy.scheduler_multi import MultiRegionScheduler, RegionJob
from aerosentinel.geosim.world import FloodWorld, GridZones
from aerosentinel.ingestion.deadletter import (
    DeadLetterQueue,
    RetryPolicy,
    ingest_with_dead_letter,
    replay_dead_letters,
)
from aerosentinel.intelligence.notifications import (
    CallbackNotifier,
    JsonlNotifier,
    NotifyingAlertEngine,
    WebhookNotifier,
)
from aerosentinel.perception.segmentation import (
    fire_mask,
    gsd_m_per_px,
    measure_from_image,
    water_mask,
)
from aerosentinel.storage.repository import InMemoryRepository
from aerosentinel_schemas import (
    AlertStatus,
    BoundingBox,
    Detection,
    GeoPoint,
    HazardType,
    Route,
    SensorType,
    Severity,
)
from aerosentinel_schemas.geo import haversine_m, offset

T0 = datetime(2026, 6, 1, tzinfo=timezone.utc)
DOCK = GeoPoint(lat=22.5, lon=88.3)
AREA = BoundingBox(south=22.5, west=88.3, north=22.51, east=88.31)


def _obs(i=0):
    return {"region_id": "r1", "zone_id": "r1/z-00", "patrol_id": "p", "sensor": "water_level",
            "timestamp": T0.isoformat(), "position": {"lat": 22.5, "lon": 88.3}, "readings": {"water_level_m": 0.1 * i}}


# ---------------------------------------------------------------- A3
class FlakyRepo(InMemoryRepository):
    def __init__(self, fail_times):
        super().__init__()
        self.fail_times = fail_times

    def add_observations(self, obs):
        if self.fail_times > 0:
            self.fail_times -= 1
            raise ConnectionError("db down")
        super().add_observations(obs)


def test_invalid_rows_are_quarantined_not_retried():
    repo, dlq = InMemoryRepository(), DeadLetterQueue()
    report = ingest_with_dead_letter([_obs(), {"bad": 1}], repo, dlq, now=T0)
    assert report.accepted == 1 and len(report.rejected) == 1
    assert dlq.counts() == {"quarantined": 1}
    assert dlq.due(T0 + timedelta(days=1)) == []            # never auto-replayed


def test_storage_failure_is_queued_then_recovered_with_backoff():
    repo, dlq = FlakyRepo(fail_times=3), DeadLetterQueue(policy=RetryPolicy(base_delay_s=10))
    report = ingest_with_dead_letter([_obs(1), _obs(2)], repo, dlq, now=T0)       # failure 1: whole batch queued
    assert report.accepted == 0 and dlq.counts() == {"pending": 2}

    first = replay_dead_letters(repo, dlq, now=T0)                                # failures 2 and 3: both retried
    assert (first.retried, first.recovered) == (2, 0)
    assert dlq.due(T0 + timedelta(seconds=5)) == []                               # backing off 10 s
    assert len(dlq.due(T0 + timedelta(seconds=10))) == 2

    second = replay_dead_letters(repo, dlq, now=T0 + timedelta(seconds=10))       # repo has recovered
    assert second.recovered == 2 and dlq.counts() == {"done": 2}
    assert len(repo.observations("r1/z-00")) == 2


def test_letters_die_after_max_attempts_and_can_be_requeued():
    dlq = DeadLetterQueue(policy=RetryPolicy(max_attempts=2, base_delay_s=1, max_delay_s=4))
    repo = FlakyRepo(fail_times=99)
    ingest_with_dead_letter([_obs()], repo, dlq, now=T0)                 # initial failure is not a retry attempt
    attempts_before = repo.fail_times
    t = T0
    for _ in range(4):
        t += timedelta(minutes=1)
        replay_dead_letters(repo, dlq, now=t)
    assert dlq.counts() == {"dead": 1}
    assert attempts_before - repo.fail_times == 2                        # exactly max_attempts tries, then it stops
    repo.fail_times = 0
    dlq.requeue(dlq.list("dead")[0].id, now=t)
    assert replay_dead_letters(repo, dlq, now=t).recovered == 1


def test_retry_policy_backoff_is_exponential_and_capped():
    p = RetryPolicy(max_attempts=9, base_delay_s=2, max_delay_s=10)
    assert [p.delay(n).total_seconds() for n in (1, 2, 3, 4, 5)] == [2, 4, 8, 10, 10]
    with pytest.raises(ValueError):
        RetryPolicy(max_attempts=0)


def test_dead_letters_survive_reopening_a_file_queue(tmp_path):
    path = tmp_path / "q" / "dlq.sqlite"
    q = DeadLetterQueue(path)
    q.add({"x": 1}, "boom", now=T0)
    q.close()
    assert DeadLetterQueue(path).list()[0].payload == {"x": 1}


# ---------------------------------------------------------------- C2
def test_battery_capacity_fades_with_cycles_and_floors():
    assert BatteryHealth(cycles=0).capacity_pct == 100
    assert BatteryHealth(fade_pct_per_100_cycles=2, cycles=500).capacity_pct == 90
    assert BatteryHealth(fade_pct_per_100_cycles=2, min_capacity_pct=60, cycles=1e6).capacity_pct == 60


def _drone(battery=100.0):
    zones = GridZones("r1", AREA)
    world = FloodWorld(zones, GeoPoint(lat=22.505, lon=88.305), T0)
    return MockDrone(world, SimClock(T0), DOCK, battery_pct=battery), zones


def test_dock_charges_only_to_degraded_capacity_and_counts_cycles():
    drone, _ = _drone(battery=40.0)
    health = BatteryHealth(fade_pct_per_100_cycles=10, cycles=100)         # capacity 90%
    dock = DockSimulator(health=health)
    dock.recharge(drone)
    assert drone.battery_level() == pytest.approx(90.0)
    assert health.cycles == pytest.approx(100.5)                           # 50% depth = 0.5 cycle
    assert dock.is_ready(90.0)                                             # 95% target capped to capacity


def test_dock_without_health_is_unchanged():
    drone, _ = _drone(battery=40.0)
    DockSimulator().recharge(drone)
    assert drone.battery_level() == 100.0


# ---------------------------------------------------------------- C4
def test_no_fly_zone_route_never_enters_zone():
    mid = offset(DOCK, north_m=550, east_m=450)
    zone = NoFlightZone(mid, 150)
    route = plan_patrol_advanced("r1", AREA, DOCK, no_fly=[zone])
    base_path = [DOCK, *plan_patrol("r1", AREA, DOCK).waypoints, DOCK]
    assert any(_segment_distance_m(a, b, mid) < zone.radius_m for a, b in zip(base_path, base_path[1:]))  # zone matters
    path = [DOCK, *route.waypoints, DOCK]
    assert all(_segment_distance_m(a, b, mid) >= zone.radius_m for a, b in zip(path, path[1:]))
    assert not any(haversine_m(p, mid) < zone.radius_m for p in route.waypoints)
    base = plan_patrol("r1", AREA, DOCK)
    assert route.est_battery_pct > 0 and len(route.waypoints) > 0
    assert route.est_duration_s != base.est_duration_s                     # the detour changes the cost


def test_dock_inside_no_fly_zone_is_rejected():
    with pytest.raises(ValueError, match="dock"):
        plan_patrol_advanced("r1", AREA, DOCK, no_fly=[NoFlightZone(DOCK, 50)])


def test_headwind_costs_more_than_tailwind_and_matches_baseline_when_calm():
    base = plan_patrol("r1", AREA, DOCK)
    calm = plan_patrol_advanced("r1", AREA, DOCK)
    assert calm.est_battery_pct == pytest.approx(base.est_battery_pct, rel=1e-6)
    windy = plan_patrol_advanced("r1", AREA, DOCK, wind=Wind(5, 90))
    assert windy.est_battery_pct > calm.est_battery_pct                    # net penalty: legs are not symmetric
    assert windy.est_duration_s > calm.est_duration_s


def test_wind_direction_semantics():
    a, b = DOCK, offset(DOCK, north_m=1000)                                # flying north
    assert Wind(5, 0).headwind_mps(a, b) == pytest.approx(5, abs=0.05)     # wind *from* north = headwind
    assert Wind(5, 180).headwind_mps(a, b) == pytest.approx(-5, abs=0.05)  # from south = tailwind
    assert Wind(5, 90).headwind_mps(a, b) == pytest.approx(0, abs=0.05)    # crosswind


def test_wind_stronger_than_airspeed_is_an_error():
    with pytest.raises(ValueError, match="headway"):
        plan_patrol_advanced("r1", AREA, DOCK, wind=Wind(12, 0), speed_mps=10)


def test_risk_weighting_samples_high_risk_zone_more_densely():
    zones = GridZones("r1", AREA)
    plain = plan_patrol_advanced("r1", AREA, DOCK, zones=zones)
    hot = plan_patrol_advanced("r1", AREA, DOCK, zones=zones, zone_risk={"r1/z-00": 1.0, "r1/z-01": 1.0, "r1/z-02": 1.0})
    assert len(hot.waypoints) > len(plain.waypoints)
    with pytest.raises(ValueError, match="zones"):
        plan_patrol_advanced("r1", AREA, DOCK, zone_risk={"r1/z-00": 1.0})


# ---------------------------------------------------------------- C5
def _cand(i, north, conf, risk=0.0):
    return Candidate(f"a{i}", offset(DOCK, north_m=north), "r1/z-00", HazardType.FLOOD, conf, risk)


def test_prioritisation_prefers_value_per_battery_and_defers_unaffordable():
    near_low, far_high = _cand(1, 200, 0.6), _cand(2, 5000, 0.95)
    assert next_target([near_low, far_high], DOCK, DOCK, 100).anomaly_id == "a1"
    order, deferred = prioritize([near_low, far_high], DOCK, DOCK, battery_pct=60)
    assert [c.anomaly_id for c in order] == ["a1"] and [c.anomaly_id for c in deferred] == ["a2"]
    assert prioritize([far_high], DOCK, DOCK, battery_pct=60)[0] == []     # visit + return would break the reserve
    assert prioritize([far_high], DOCK, DOCK, battery_pct=100)[0] == [far_high]


def test_investigate_many_stops_when_battery_runs_down():
    drone, _ = _drone()
    ctrl = InvestigationController(drone, lambda ev: (True, 0.9, HazardType.FLOOD), dock_position=DOCK)
    cands = [_cand(i, 1500 * (i + 1), 0.9) for i in range(8)]   # out to 12 km: the last ones are out of reach
    costing = Costing(drain_pct_per_km=ctrl.estimated_drain_pct_per_km, reserve_pct=ctrl.minimum_battery_pct)
    results, deferred = investigate_many(ctrl, cands, "r1", DOCK)
    assert results and deferred and len(results) + len(deferred) == 8
    assert drone.battery_level() >= costing.reserve_pct - 1e-6              # never dipped into the reserve


def test_replan_remaining_keeps_a_prefix_that_still_allows_return():
    wps = [offset(DOCK, north_m=1000 * i) for i in range(1, 8)]
    kept, dropped = replan_remaining(wps, DOCK, DOCK, battery_pct=60)
    assert kept == wps[:len(kept)] and kept + dropped == wps and dropped
    last = kept[-1]
    assert 60 - haversine_m(DOCK, last) / 1000 * 4 * 2 >= 20 - 1e-6        # out-and-back above reserve
    assert replan_remaining(wps, DOCK, DOCK, battery_pct=100)[1] == wps[len(replan_remaining(wps, DOCK, DOCK, 100)[0]):]


def test_patrol_uses_injected_planner_and_prioritizes_geolocated_detections():
    drone, zones = _drone()
    waypoint = offset(DOCK, north_m=80)
    target = offset(waypoint, east_m=80)
    route = Route(region_id="r1", waypoints=[waypoint], est_duration_s=30, est_battery_pct=1)

    class Detector:
        def detect(self, observation):
            return [Detection(
                observation_id=observation.id,
                hazard=HazardType.FLOOD,
                confidence=0.9,
                geo=target,
                model_version="test",
            )]

    scheduler = MissionScheduler(
        drone,
        drone.clock,
        DockSimulator(),
        zones,
        DOCK,
        sensors=(SensorType.WATER_LEVEL,),
        detector=Detector(),
        verifier=lambda _: (True, 0.9, HazardType.FLOOD),
        route_planner=lambda *_: route,
    )
    result = scheduler.run_patrol()
    assert result.route is route
    assert len(result.investigations) == 1
    assert result.investigations[0].verified
    assert result.deferred_investigations == []


# ---------------------------------------------------------------- C3
SMALL = BoundingBox(south=22.5, west=88.3, north=22.504, east=88.304)     # ~440 m square: one patrol << battery


def _sched(region, clock, drone, interval_h):
    zones = GridZones(region, SMALL)
    return MissionScheduler(drone, clock, DockSimulator(), zones, DOCK,
                            interval=timedelta(hours=interval_h), sensors=(SensorType.WATER_LEVEL,))


def test_multi_region_runs_regions_in_due_order_without_overlap():
    zones = GridZones("a", SMALL)
    clock = SimClock(T0)
    drone = MockDrone(FloodWorld(zones, GeoPoint(lat=22.502, lon=88.302), T0), clock, DOCK)
    a, b = _sched("a", clock, drone, 6), _sched("b", clock, drone, 4)
    multi = MultiRegionScheduler([RegionJob(a, priority=0), RegionJob(b, priority=5)])
    results = multi.run_until(T0 + timedelta(hours=12))
    regions = [r.route.region_id for r in results]
    assert regions[0] == "b"                                               # same due time: higher priority first
    assert set(regions) == {"a", "b"}
    for prev, nxt in zip(results, results[1:]):
        assert nxt.started >= prev.finished                                # one drone, never concurrent
    assert multi.errors == []
    assert len(results) >= 5                                               # a: 0,6 ; b: 0,4,8 (plus recharge time)


def test_failing_region_is_parked_without_blocking_the_other():
    clock = SimClock(T0)
    zones = GridZones("a", SMALL)
    drone = MockDrone(FloodWorld(zones, GeoPoint(lat=22.502, lon=88.302), T0), clock, DOCK)
    ok = _sched("a", clock, drone, 6)
    huge = MissionScheduler(drone, clock, DockSimulator(), GridZones("big", AREA), DOCK,
                            interval=timedelta(hours=1), sensors=(SensorType.WATER_LEVEL,))   # never fits the battery
    multi = MultiRegionScheduler([RegionJob(huge, priority=9), RegionJob(ok)], max_consecutive_failures=2)
    results = multi.run_until(T0 + timedelta(hours=20))
    assert {r.route.region_id for r in results} == {"a"}
    assert [rid for rid, _ in multi.errors] == ["big", "big"]              # parked after two failures


def test_multi_region_does_not_retry_patrol_after_non_battery_runtime_error():
    clock = SimClock(T0)
    zones = GridZones("a", SMALL)
    drone = MockDrone(FloodWorld(zones, GeoPoint(lat=22.502, lon=88.302), T0), clock, DOCK)
    calls = []

    def failing_sink(_):
        calls.append(True)
        raise RuntimeError("sink unavailable")

    scheduler = MissionScheduler(
        drone, clock, DockSimulator(), zones, DOCK,
        interval=timedelta(hours=1),
        sensors=(SensorType.WATER_LEVEL,),
        sink=failing_sink,
    )
    multi = MultiRegionScheduler([RegionJob(scheduler)], max_consecutive_failures=1)
    assert multi.run_until(T0 + timedelta(hours=1)) == []
    assert len(calls) == 1
    assert len(multi.errors) == 1


def test_multi_region_rejects_mismatched_drones_and_duplicate_regions():
    clock = SimClock(T0)
    d1, _ = _drone()
    d2, _ = _drone()
    with pytest.raises(ValueError, match="share"):
        MultiRegionScheduler([RegionJob(_sched("a", clock, d1, 6)), RegionJob(_sched("b", clock, d2, 6))])
    shared = MockDrone(
        FloodWorld(GridZones("a", SMALL), GeoPoint(lat=22.502, lon=88.302), T0), clock, DOCK
    )
    with pytest.raises(ValueError, match="unique"):
        MultiRegionScheduler([
            RegionJob(_sched("a", clock, shared, 6)),
            RegionJob(_sched("a", clock, shared, 6)),
        ])


# ---------------------------------------------------------------- D2
def _img(h=40, w=40, color=(90, 120, 70)):
    return np.full((h, w, 3), color, dtype=np.uint8)


def test_gsd_formula():
    assert gsd_m_per_px(100, sensor_width_mm=13.2, focal_length_mm=8.8, image_width_px=5280) == pytest.approx(0.0284, abs=1e-4)
    with pytest.raises(ValueError):
        gsd_m_per_px(0, sensor_width_mm=1, focal_length_mm=1, image_width_px=1)


def test_water_and_fire_masks_pick_the_right_pixels():
    img = _img()
    img[:10, :10] = (30, 70, 200)        # water: 100 px
    img[20:30, 20:30] = (250, 120, 30)   # fire: 100 px
    assert water_mask(img).sum() == 100 and fire_mask(img).sum() == 100
    assert not (water_mask(img) & fire_mask(img)).any()


def test_area_is_calibrated_by_gsd_and_restricted_to_bbox():
    img = _img()
    img[:10, :10] = (30, 70, 200)
    img[30:40, 30:40] = (30, 70, 200)    # a second pond outside the detection box
    full = Detection(observation_id="o", hazard=HazardType.FLOOD, confidence=0.9, model_version="t")
    boxed = full.model_copy(update={"bbox_xywh": (0.125, 0.125, 0.25, 0.25)})   # top-left quarter
    m_full, m_box = measure_from_image(full, img, 0.5), measure_from_image(boxed, img, 0.5)
    assert m_full.value == pytest.approx(200 * 0.25) and m_box.value == pytest.approx(100 * 0.25)
    assert m_box.unit == "m2" and m_box.metric == "flooded_area" and 0 < m_box.uncertainty < m_box.value


def test_measurement_declines_when_evidence_is_thin_or_hazard_unsupported():
    img = _img()
    img[0, :5] = (30, 70, 200)
    flood = Detection(observation_id="o", hazard=HazardType.FLOOD, confidence=0.9, model_version="t")
    assert measure_from_image(flood, img, 0.5) is None
    assert measure_from_image(flood.model_copy(update={"hazard": HazardType.SMOKE}), img, 0.5) is None
    with pytest.raises(ValueError):
        water_mask(np.zeros((4, 4)))


# ---------------------------------------------------------------- D5
def _engine(**kw):
    sent = []
    eng = NotifyingAlertEngine(InMemoryRepository(), [CallbackNotifier(lambda a, e: sent.append((e, a.severity)))], **kw)
    return eng, sent


def _det(hazard=HazardType.FLOOD):
    return Detection(observation_id="o", hazard=hazard, confidence=0.9, model_version="t")


def test_notifies_on_creation_and_escalation_but_not_on_repeats():
    eng, sent = _engine()
    eng.on_detection(_det(), "r1", "r1/z-00", verified=False)            # WATCH: below threshold
    assert sent == []
    eng.on_detection(_det(), "r1", "r1/z-00", verified=True)             # WARNING: crosses threshold
    eng.on_detection(_det(), "r1", "r1/z-00", verified=True)             # repeat: silent
    assert sent == [("escalated", Severity.WARNING)]
    eng.on_detection(_det(), "r1", "r1/z-01", verified=True)             # new zone
    assert sent[-1] == ("created", Severity.WARNING) and len(sent) == 2


def test_stale_alerts_are_resolved_once_and_new_alert_can_reopen():
    eng, sent = _engine(resolve_after=timedelta(hours=6))
    a = eng.on_detection(_det(), "r1", "r1/z-00", verified=True)
    assert eng.resolve_stale("r1", a.updated_at + timedelta(hours=5)) == []
    done = eng.resolve_stale("r1", a.updated_at + timedelta(hours=7))
    assert [x.status for x in done] == [AlertStatus.RESOLVED]
    assert eng.resolve_stale("r1", a.updated_at + timedelta(hours=9)) == []     # not resolved twice
    assert sent[-1][0] == "resolved"
    again = eng.on_detection(_det(), "r1", "r1/z-00", verified=True)
    assert again.id != a.id and sent[-1][0] == "created"                        # fresh alert, not a revival


def test_failing_notifier_does_not_break_alerting_or_other_channels(tmp_path):
    ok = []

    def boom(alert, event):
        raise RuntimeError("smtp down")

    eng = NotifyingAlertEngine(InMemoryRepository(), [CallbackNotifier(boom), JsonlNotifier(tmp_path / "n" / "a.jsonl"),
                                                       CallbackNotifier(lambda a, e: ok.append(e))])
    eng.on_detection(_det(), "r1", "r1/z-00", verified=True)
    assert ok == ["created"] and len(eng.repo.alerts("r1")) == 1
    assert '"event": "created"' in (tmp_path / "n" / "a.jsonl").read_text()


def test_webhook_posts_json_and_validates_url():
    calls = []
    hook = WebhookNotifier("https://example.test/hook", opener=lambda req, timeout: calls.append((req, timeout)),
                           headers={"X-Token": "t"})
    eng = NotifyingAlertEngine(InMemoryRepository(), [hook])
    eng.on_detection(_det(HazardType.FIRE), "r1", "r1/z-00", verified=True)
    req, timeout = calls[0]
    assert req.get_method() == "POST" and timeout == 5.0 and req.get_header("X-token") == "t"
    assert b'"hazard": "fire"' in req.data
    with pytest.raises(ValueError):
        WebhookNotifier("file:///etc/passwd")
