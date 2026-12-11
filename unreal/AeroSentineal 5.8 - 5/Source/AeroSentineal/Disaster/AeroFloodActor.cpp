// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroFloodActor.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "UObject/ConstructorHelpers.h"
#include "World/AeroHighlandLandscape.h"

AAeroFloodActor::AAeroFloodActor()
{
	DisasterType = EAeroDisasterType::Flood;

	TriggerDurationSimSeconds = 10.0f;
	DevelopDurationSimSeconds = 240.0f;
	PeakDurationSimSeconds = 120.0f;
	RecedeDurationSimSeconds = 300.0f;

	InitialRadiusCm = 4000.0f;
	MaxRadiusCm = 14000.0f;

	WaterSurface = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("WaterSurface"));
	WaterSurface->SetupAttachment(SceneRoot);
	WaterSurface->SetMobility(EComponentMobility::Movable);
	WaterSurface->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	WaterSurface->SetGenerateOverlapEvents(false);
	WaterSurface->SetCastShadow(false);
	WaterSurface->SetVisibility(false);

	// Engine content is referenced, never duplicated: a 100 cm cylinder squashed into a thin disc.
	// A disc rather than a plane because the footprint the truth is labelled with is a circle: a square
	// water surface contradicts its own label at all four corners.
	static ConstructorHelpers::FObjectFinder<UStaticMesh> DiscFinder(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	if (DiscFinder.Succeeded())
	{
		WaterSurface->SetStaticMesh(DiscFinder.Object);
	}
}

void AAeroFloodActor::ApplyDisasterState()
{
	if (!WaterSurface)
	{
		return;
	}

	const bool bVisible = Severity > KINDA_SMALL_NUMBER;
	WaterSurface->SetVisibility(bVisible);

	if (!bVisible)
	{
		return;
	}

	// The engine cylinder is 100 cm across, so a footprint radius of R maps to a scale of R / 50.
	const float RadiusScale = FMath::Max(AffectedRadiusCm, 10.0f) / 50.0f;
	WaterSurface->SetWorldScale3D(FVector(RadiusScale, RadiusScale, 0.01f));

	// The surface height IS the reported waterline. There is no separate visual approximation to drift.
	WaterSurface->SetWorldLocation(FVector(Origin.X, Origin.Y, GetWaterSurfaceZ()));
}

float AAeroFloodActor::GetWaterSurfaceZ() const
{
	// Direct rainfall on the inundation, on top of the catchment hydrograph the life cycle models. The
	// term is zero until the local storm is heavier than the design intensity, so a scenario authored
	// under ordinary weather keeps exactly the depth it was authored with.
	const float DesignStorm = FMath::Max(DesignStormMmPerHour, 1.0f);
	const float StormExcess = FMath::Clamp((EnvironmentPrecipitationMmPerHour - DesignStormMmPerHour) / DesignStorm, 0.0f, 1.0f);
	const float DirectDepthCm = PeakWaterDepthCm * DirectRainfallDepthFraction * StormExcess;

	return static_cast<float>(Origin.Z) + (PeakWaterDepthCm + DirectDepthCm) * Severity;
}

float AAeroFloodActor::ComputeAffectedRadiusCm(float InSeverity) const
{
	// Shallow-water celerity: c = sqrt(g * h). The front is driven by the depth the water has reached, so
	// the radius grows at sqrt(severity) rather than linearly - a shallow flood creeps, a deep one races.
	// g = 981 cm/s^2, and PeakFrontSpeedCmPerSec is that celerity at the design depth, which is why the
	// ratio is taken rather than the absolute value.
	const float DepthRatio = FMath::Sqrt(FMath::Clamp(InSeverity, 0.0f, 1.0f));
	const float FrontSpeedCmPerSec = PeakFrontSpeedCmPerSec * DepthRatio;

	const float ReachCm = InitialRadiusCm + FrontSpeedCmPerSec * static_cast<float>(GetFrontAdvanceSeconds());
	return FMath::Clamp(ReachCm, InitialRadiusCm, MaxRadiusCm);
}

FAeroGroundTruth AAeroFloodActor::GetGroundTruthAtLocation(const FVector& WorldLocation) const
{
	FAeroGroundTruth Truth = Super::GetGroundTruthAtLocation(WorldLocation);

	if (Truth.DisasterType != EAeroDisasterType::Flood)
	{
		return Truth;
	}

	// Water finds its own level. The depth is the waterline minus the ground UNDER THIS POINT, so the
	// flood pools in the low ground and a rise standing inside the circle stays dry - which is exactly
	// what a water-level sensor flown over that rise would measure.
	UWorld* World = GetWorld();
	FHitResult Ground;
	if (World && AAeroHighlandLandscape::TraceTerrain(*World, WorldLocation, Ground))
	{
		const float DepthCm = GetWaterSurfaceZ() - static_cast<float>(Ground.ImpactPoint.Z);
		if (DepthCm <= 0.0f)
		{
			// Above the waterline: inside the circle geometrically, but not part of the flood.
			return FAeroGroundTruth();
		}

		Truth.WaterDepthCm = DepthCm;
	}
	else
	{
		// No landscape under the point (a cell that is not loaded): the nominal depth is the only
		// honest answer, and the terrain_dependent flag on the block says so.
		Truth.WaterDepthCm = GetWaterSurfaceZ() - static_cast<float>(Origin.Z);
	}

	return Truth;
}

float AAeroFloodActor::GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const
{
	// Open water is cooler than the land it covers; only over the inundation itself.
	return RadialFalloff(WorldLocation) > 0.0f ? -SurfaceCoolingCelsius * Severity : 0.0f;
}

FAeroEnvironmentalDelta AAeroFloodActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;

	const float Falloff = RadialFalloff(WorldLocation);
	if (Falloff <= 0.0f)
	{
		return Delta;
	}

	// Evaporative cooling over open water, strongest over the middle of the inundation.
	Delta.TemperatureDeltaC = -PeakCoolingCelsius * Severity * Falloff;

	return Delta;
}
