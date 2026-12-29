"""Run the team C4 and C5 modules with a mock flood and save JSON evidence."""
import json
from datetime import datetime, timezone

from aerosentinel.autonomy.clock import SimClock
from aerosentinel.autonomy.investigation import InvestigationController
from aerosentinel.autonomy.mock_drone import MockDrone
from aerosentinel.autonomy.planner import fits_battery, plan_patrol
from aerosentinel.geosim.world import FloodWorld, GridZones
from aerosentinel_schemas import BoundingBox, GeoPoint, HazardType, SensorType

region = "c4-c5-demo"
dock = GeoPoint(lat=22.5, lon=88.3)
target = GeoPoint(lat=22.502, lon=88.302)
area = BoundingBox(south=22.5, west=88.3, north=22.504, east=88.304)
now = datetime(2026, 6, 1, tzinfo=timezone.utc)
world = FloodWorld(GridZones(region, area), target, now)
drone = MockDrone(world, SimClock(now), dock, battery_pct=100.0)


def demo_verifier(observations):
    # This demonstration checks sensor coverage with synthetic observations.
    water_samples = sum(row.sensor == SensorType.WATER_LEVEL for row in observations)
    verified = water_samples == 4
    return verified, 1.0 if verified else 0.0, HazardType.FLOOD if verified else None


route = plan_patrol(region, area, dock)
controller = InvestigationController(drone, demo_verifier)
investigation = controller.investigate("demo-flood", target, region, f"{region}/z-1")
assert len(route.waypoints) > 0 and fits_battery(route, 100.0)
assert investigation.verified and len(investigation.evidence_observation_ids) == 8
print(json.dumps({
    "source": "team Python modules with mock drone and synthetic flood",
    "verification_rule": "four water-level observations received",
    "c4": {
        "waypoints": len(route.waypoints),
        "estimated_duration_s": round(route.est_duration_s, 2),
        "estimated_battery_pct": round(route.est_battery_pct, 2),
    },
    "c5": {
        "verified_by_demo_rule": investigation.verified,
        "evidence_observations": len(investigation.evidence_observation_ids),
        "final_controller_state": controller.state.value,
    },
}, indent=2))
