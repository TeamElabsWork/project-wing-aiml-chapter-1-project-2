// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroEarthquakeActor.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "UObject/ConstructorHelpers.h"

AAeroEarthquakeActor::AAeroEarthquakeActor()
{
	DisasterType = EAeroDisasterType::Earthquake;

	// A quake is over almost as soon as it starts: a short, violent main shock, then a long aftershock
	// tail. That is why it is the one family whose Peak hold is shorter than its recession.
	TriggerDurationSimSeconds = 8.0f;
	DevelopDurationSimSeconds = 30.0f;
	PeakDurationSimSeconds = 40.0f;
	RecedeDurationSimSeconds = 240.0f;

	InitialRadiusCm = 2000.0f;
	MaxRadiusCm = 20000.0f;

	Rupture = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Rupture"));
	Rupture->SetupAttachment(SceneRoot);
	Rupture->SetMobility(EComponentMobility::Movable);
	Rupture->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Rupture->SetGenerateOverlapEvents(false);
	Rupture->SetVisibility(false);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
	if (Cube.Succeeded())
	{
		Rupture->SetStaticMesh(Cube.Object);
	}
}

float AAeroEarthquakeActor::GetSeismicReachCm() const
{
	return FMath::Max(AffectedRadiusCm * FMath::Max(SeismicRadiusMultiplier, 1.0f), 1.0f);
}

float AAeroEarthquakeActor::GetSeismicIntensityAtLocation(const FVector& WorldLocation) const
{
	if (Phase == EAeroDisasterPhase::Idle || Phase == EAeroDisasterPhase::Terminated)
	{
		return 0.0f;
	}

	const float Reach = GetSeismicReachCm();
	const float DistanceCm = FVector::Dist2D(WorldLocation, GetFootprintCentre());
	if (DistanceCm > Reach)
	{
		return 0.0f;
	}

	// Linear falloff from the epicentre outward: the near field shakes hardest, and the far field only
	// rattles. Realised severity keeps the shaking aligned with the label and configured peak.
	const float Falloff = 1.0f - DistanceCm / Reach;
	return FMath::Clamp(PeakSeismicIntensity * Severity * Falloff, 0.0f, 1.0f);
}

FAeroGroundTruth AAeroEarthquakeActor::GetGroundTruthAtLocation(const FVector& WorldLocation) const
{
	FAeroGroundTruth Truth;

	if (Phase == EAeroDisasterPhase::Idle || Phase == EAeroDisasterPhase::Terminated)
	{
		return Truth;
	}

	const float Intensity = GetSeismicIntensityAtLocation(WorldLocation);
	if (Intensity <= 0.0f)
	{
		return Truth;
	}

	Truth.DisasterType = DisasterType;
	Truth.DisasterPhase = Phase;
	Truth.InstanceId = InstanceId;
	Truth.Severity = Severity;
	Truth.DistanceToOriginCm = FVector::Dist2D(WorldLocation, GetFootprintCentre());
	Truth.AffectedRadiusCm = GetSeismicReachCm();
	Truth.SeismicIntensity = Intensity;

	return Truth;
}

void AAeroEarthquakeActor::ApplyDisasterState()
{
	if (!Rupture)
	{
		return;
	}

	const bool bVisible = Severity > KINDA_SMALL_NUMBER;
	Rupture->SetVisibility(bVisible);
	if (!bVisible)
	{
		return;
	}

	const float Extent = FMath::Max(AffectedRadiusCm, 200.0f);
	const FVector Size = Rupture->GetStaticMesh()
		? Rupture->GetStaticMesh()->GetBoundingBox().GetSize().ComponentMax(FVector(1.0f))
		: FVector(100.0f);

	// The engine cube is 100 uu; squash it into a slab lying on the ground so the rupture reads as a
	// broken surface rather than a box sitting on the hillside.
	const FVector Scale = FVector(2.0f * Extent, 2.0f * Extent, 60.0f) / Size;
	Rupture->SetWorldTransform(FTransform(FRotator::ZeroRotator, Origin, Scale));
}

FAeroEnvironmentalDelta AAeroEarthquakeActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;

	const float Falloff = RadialFalloff(WorldLocation);
	if (Falloff <= 0.0f)
	{
		return Delta;
	}

	// No combustion and no water: a quake's atmospheric signature is dust from the rupture.
	Delta.Pm25DeltaUgPerM3 = PeakPm25DeltaUgPerM3 * Severity * Falloff;
	Delta.VisibilityLossFraction = PeakVisibilityLossFraction * Severity * Falloff;

	return Delta;
}
