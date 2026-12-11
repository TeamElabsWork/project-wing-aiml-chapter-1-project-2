// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroLandslideActor.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "NiagaraComponent.h"
#include "NiagaraSystem.h"
#include "UObject/ConstructorHelpers.h"
#include "World/AeroHighlandLandscape.h"

AAeroLandslideActor::AAeroLandslideActor()
{
	DisasterType = EAeroDisasterType::Landslide;

	// Slope failure is abrupt: a short trigger, a fast develop, and a long tail of settling debris.
	TriggerDurationSimSeconds = 4.0f;
	DevelopDurationSimSeconds = 90.0f;
	PeakDurationSimSeconds = 150.0f;
	RecedeDurationSimSeconds = 260.0f;

	InitialRadiusCm = 1200.0f;
	MaxRadiusCm = 7000.0f;

	DebrisMass = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("DebrisMass"));
	DebrisMass->SetupAttachment(SceneRoot);
	DebrisMass->SetMobility(EComponentMobility::Movable);
	DebrisMass->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	DebrisMass->SetGenerateOverlapEvents(false);
	DebrisMass->SetVisibility(false);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Rock(
		TEXT("/Game/AeroSentinel/World/Vegetation/SM_Veg_Boulder.SM_Veg_Boulder"));
	DebrisMass->SetStaticMesh(Rock.Object);

	// The tumbling debris and dust that make the slide read as an event rather than a growing box.
	DebrisFX = CreateDefaultSubobject<UNiagaraComponent>(TEXT("DebrisFX"));
	DebrisFX->SetupAttachment(SceneRoot);
	DebrisFX->SetMobility(EComponentMobility::Movable);
	DebrisFX->bAutoActivate = false;

	static ConstructorHelpers::FObjectFinder<UNiagaraSystem> DebrisSystemFinder(
		TEXT("/Game/AeroSentinel/VFX/NS_AeroLandslideDebris.NS_AeroLandslideDebris"));
	if (DebrisSystemFinder.Succeeded())
	{
		DebrisFX->SetAsset(DebrisSystemFinder.Object);
	}
}

float AAeroLandslideActor::ComputeRunoutDistanceCm() const
{
	if (CachedRunoutCm >= 0.0f)
	{
		return CachedRunoutCm;
	}

	UWorld* World = GetWorld();
	const FVector Direction = SlideDirection.GetSafeNormal();
	if (!World || Origin.IsNearlyZero() || Direction.IsNearlyZero())
	{
		// Nothing to probe: no world, or the crest has not been placed yet. The authored distance stands
		// for this call and the probe is retried next time rather than cached as the real answer.
		return SlideDistanceCm;
	}

	// Walk the failure path and find the lowest ground it reaches: the debris stops where the descent
	// bottoms out, so that low point is the drop the mass actually fell.
	float LowestGroundZ = Origin.Z;
	const int32 Steps = 24;
	for (int32 Step = 1; Step <= Steps; ++Step)
	{
		const float DistanceCm = RunoutProbeCm * static_cast<float>(Step) / static_cast<float>(Steps);
		FHitResult Ground;
		if (AAeroHighlandLandscape::TraceTerrain(*World, Origin + Direction * DistanceCm, Ground))
		{
			LowestGroundZ = FMath::Min(LowestGroundZ, static_cast<float>(Ground.ImpactPoint.Z));
		}
	}

	const float FallHeightCm = Origin.Z - LowestGroundZ;
	if (FallHeightCm <= 50.0f)
	{
		// Flat ground offers no drop to compute a run-out from, so the authored distance stands. That is the
		// floor of the model rather than a physical prediction; terrain is what moves it off the floor.
		CachedRunoutCm = SlideDistanceCm;
		return CachedRunoutCm;
	}

	const float TanReach = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(TravelAngleDeg, 5.0f, 60.0f)));
	CachedRunoutCm = FMath::Clamp(FallHeightCm / FMath::Max(TanReach, KINDA_SMALL_NUMBER), 0.0f, SlideDistanceCm);

	return CachedRunoutCm;
}

FVector AAeroLandslideActor::GetDebrisFrontLocation() const
{
	const FVector Direction = SlideDirection.GetSafeNormal();
	// The plume and footprint shrink during recession. Deposited debris stays at the toe.
	const float TravelFraction = Phase == EAeroDisasterPhase::Receding || Phase == EAeroDisasterPhase::Terminated
		? FMath::Clamp(PeakSeverity, 0.0f, 1.0f) : Severity;

	FVector Front = Origin + Direction * (ComputeRunoutDistanceCm() * TravelFraction);

	// A run-out follows the ground it runs over. Debris that keeps the height of the crest it started
	// on hangs in mid-air over the valley floor: visible in an RGB frame, and worse, it puts the truth
	// footprint where no material actually is.
	UWorld* World = GetWorld();
	FHitResult Ground;
	if (World && AAeroHighlandLandscape::TraceTerrain(*World, Front, Ground))
	{
		Front.Z = Ground.ImpactPoint.Z;
	}

	return Front;
}

FVector AAeroLandslideActor::GetFootprintCentre() const
{
	// The hazard is where the debris is, not where the slope first gave way.
	return GetDebrisFrontLocation();
}

void AAeroLandslideActor::ApplyDisasterState()
{
	if (!DebrisMass)
	{
		return;
	}

	const bool bVisible = Severity > KINDA_SMALL_NUMBER;
	DebrisMass->SetVisibility(bVisible);

	if (!bVisible)
	{
		if (DebrisFX != nullptr && DebrisFX->IsActive())
		{
			DebrisFX->Deactivate();
		}

		return;
	}

	const FVector Front = GetDebrisFrontLocation();
	if (const UStaticMesh* Mesh = DebrisMass->GetStaticMesh())
	{
		const FBox Bounds = Mesh->GetBoundingBox();
		const FVector Size = Bounds.GetSize().ComponentMax(FVector(1));
		const FVector Scale = FVector(2 * AffectedRadiusCm, 1.45f * AffectedRadiusCm, DebrisHeightCm) / Size;
		const FQuat Rotation = SlideDirection.ToOrientationQuat();
		const FVector Base(Bounds.GetCenter().X, Bounds.GetCenter().Y, Bounds.Min.Z);
		DebrisMass->SetWorldTransform(FTransform(Rotation, Front - Rotation.RotateVector(Base * Scale), Scale));
	}

	if (DebrisFX != nullptr)
	{
		// The cascade is authored on a 5000 cm footprint pointing along local +X, so the actor's
		// reach scales it and the downslope direction orients it.
		const float CascadeScale = FMath::Max(AffectedRadiusCm, 250.0f) * 2.0f / 5000.0f;
		DebrisFX->SetWorldLocation(Front);
		DebrisFX->SetWorldRotation(FRotator(0.0f, SlideDirection.GetSafeNormal().Rotation().Yaw, 0.0f));
		DebrisFX->SetWorldScale3D(FVector(CascadeScale, CascadeScale, 1.0f));

		if (!DebrisFX->IsActive())
		{
			DebrisFXSeverity = -1.0f;
			DebrisFX->Activate(true);
		}

		if (!FMath::IsNearlyEqual(Severity, DebrisFXSeverity, 0.01f))
		{
			DebrisFXSeverity = Severity;
			DebrisFX->SetFloatParameter(TEXT("Severity"), Severity);
		}
	}
}

FAeroEnvironmentalDelta AAeroLandslideActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;

	const float Falloff = RadialFalloff(WorldLocation);
	if (Falloff <= 0.0f)
	{
		return Delta;
	}

	// Moving rock and soil raises dust; there is no thermal or combustion signature.
	Delta.Pm25DeltaUgPerM3 = PeakPm25DeltaUgPerM3 * Severity * Falloff;
	Delta.VisibilityLossFraction = PeakVisibilityLossFraction * Severity * Falloff;

	return Delta;
}
