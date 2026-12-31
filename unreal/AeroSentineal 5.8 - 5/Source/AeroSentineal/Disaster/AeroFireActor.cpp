// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroFireActor.h"

#include "Components/PointLightComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Disaster/AeroHazardVisuals.h"
#include "World/AeroLivingWorldSubsystem.h"

AAeroFireActor::AAeroFireActor()
{
	DisasterType = EAeroDisasterType::ForestFire;

	// A fire front moves far faster than a flood: minutes to build, a couple of minutes at peak.
	TriggerDurationSimSeconds = 6.0f;
	DevelopDurationSimSeconds = 180.0f;
	PeakDurationSimSeconds = 120.0f;
	RecedeDurationSimSeconds = 240.0f;

	InitialRadiusCm = 800.0f;
	MaxRadiusCm = 15000.0f;

	FireLight = CreateDefaultSubobject<UPointLightComponent>(TEXT("FireLight"));
	FireLight->SetupAttachment(SceneRoot);
	FireLight->SetMobility(EComponentMobility::Movable);
	FireLight->SetIntensity(0.0f);
	FireLight->SetAttenuationRadius(2000.0f);
	FireLight->SetVisibility(false);
}

void AAeroFireActor::ChangeWorld(bool bActive)
{
	if (!bActive && !bGroundBurnt) return;
	bGroundBurnt = bActive;
	// Ground and trees behind the front are charred by the materials themselves.
	AeroHazard::SetSurfaceValue(GetWorld(), TEXT("Burn"), FLinearColor(Origin.X, Origin.Y, AffectedRadiusCm * 0.93f, bActive ? GetTraceStrength() : 0.0f));
}

void AAeroFireActor::DrawHazard()
{
	if (!Flames)
	{
		Flames = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Flame);
		Smoke = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Puff);
		FRandomStream Random(GetTypeHash(FIntVector(Origin)));
		if (auto* Living = GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>())
		{
			for (const FAeroTree& Tree : Living->GetTrees())
			{
				if (FVector::DistSquared2D(Tree.Location, Origin) < FMath::Square(MaxRadiusCm)) Fuel.Add(Tree.Location);
			}
		}
		for (int32 Index = 0; Index < 260; ++Index)
		{
			const double Angle = Random.FRandRange(0.0f, UE_TWO_PI), Distance = MaxRadiusCm * FMath::Pow(Random.FRand(), 0.8f);
			Fuel.Add(AeroHazard::OnGround(*GetWorld(), Origin + Distance * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0)));
		}
		Fuel.Sort([this](const FVector& A, const FVector& B) { return FVector::DistSquared2D(A, Origin) < FVector::DistSquared2D(B, Origin); });
	}

	const double Now = ElapsedSimSeconds;
	const float Radius = FMath::Max(AffectedRadiusCm, 200.0f);
	const FVector Wind = GetWindVelocity();
	const FVector Lean = (FVector::UpVector + Wind / 1400.0).GetSafeNormal();
	const int32 Burning = Algo::LowerBoundBy(Fuel, FMath::Square(static_cast<double>(Radius)), [this](const FVector& P) { return FVector::DistSquared2D(P, Origin); });
	constexpr int32 MaxFlames = 420;
	TArray<AeroHazard::FPiece> Pieces;
	Pieces.SetNum(MaxFlames);
	for (AeroHazard::FPiece& Piece : Pieces) Piece.Transform = FTransform(FQuat::Identity, Origin, FVector(0.001));
	// The newest fuel first: that is the burning front.
	for (int32 Slot = 0; Slot < FMath::Min(Burning, MaxFlames / 2); ++Slot)
	{
		const int32 Index = Burning - 1 - Slot;
		const FVector& Place = Fuel[Index];
		FRandomStream Random(Index * 31 + 7);
		const float Behind = (Radius - FVector::Dist2D(Place, Origin)) / (0.3f * Radius + 900.0f);
		const float Strength = Severity * (Behind < 1.0f ? FMath::Min(Behind * 6.0f + 0.2f, 1.0f) * (1.0f - 0.6f * Behind) : Random.FRand() < 0.35f ? 0.3f : 0.0f);
		if (Strength < 0.03f) continue;
		for (int32 Tongue = 0; Tongue < 2; ++Tongue)
		{
			const float Offset = Random.FRandRange(0.0f, 100.0f);
			const float Flicker = 0.8f + 0.2f * FMath::Sin(Now * Random.FRandRange(6.0f, 11.0f) + Offset);
			const float Height = Random.FRandRange(1100.0f, 2500.0f) * (0.35f + 0.65f * Strength) * Flicker;
			const float Width = Random.FRandRange(380.0f, 650.0f) * (0.5f + 0.5f * Strength);
			const FVector Foot = Place + FVector(Random.FRandRange(-180.f, 180.f), Random.FRandRange(-180.f, 180.f), 0.0);
			AeroHazard::FPiece& Piece = Pieces[Slot * 2 + Tongue];
			Piece.Transform = FTransform(FQuat::FindBetweenNormals(FVector::UpVector, Lean), Foot + Lean * Height * 0.42f, FVector(Width, Width, Height) / 100.0);
			Piece.Colour = FLinearColor(Offset / 100.0f, 0.0f, 0.0f, Strength);
		}
	}
	AeroHazard::SetPieces(Flames, Pieces);

	AeroHazard::FPuffs Puffs;
	Puffs.Count = 110;
	Puffs.Seed = GetTypeHash(FIntVector(Origin));
	Puffs.LifeSeconds = 22.0f;
	Puffs.RiseCmPerSec = 260.0f;
	Puffs.Drift = Wind * 0.9;
	Puffs.SizeFromCm = 450.0f + 0.03f * Radius;
	Puffs.SizeToCm = 2600.0f + 0.10f * Radius;
	Puffs.From = FLinearColor(0.025f, 0.022f, 0.020f);
	Puffs.To = FLinearColor(0.150f, 0.145f, 0.140f);
	Puffs.Opacity = 0.75f * FMath::Clamp(0.25f + Severity, 0.0f, 1.0f) * GetTraceStrength();
	AeroHazard::SetPuffs(Smoke, Puffs, Now, [this, Burning](FRandomStream& Random)
	{
		// Mostly from the front, some from what still smoulders behind it.
		const int32 Index = FMath::Max(Burning - 1 - FMath::FloorToInt32(Burning * FMath::Square(Random.FRand())), 0);
		return Fuel.IsEmpty() ? Origin : Fuel[FMath::Min(Index, Fuel.Num() - 1)] + FVector(0, 0, 500);
	});

	if (FireLight)
	{
		// Flicker is a function of simulation time, so a replayed episode is bit-identical.
		const float Flicker = 0.85f + 0.15f * FMath::Sin(static_cast<float>(Now) * 11.0f);
		FireLight->SetVisibility(true);
		FireLight->SetLightColor(FLinearColor(1.0f, 0.42f, 0.12f));
		FireLight->SetWorldLocation(Origin + FVector(0, 0, 1200));
		FireLight->SetIntensity(PeakLightIntensityLumens * 40.0f * Severity * Flicker);
		FireLight->SetAttenuationRadius(Radius * 1.5f + 1500.0f);
	}
}

float AAeroFireActor::ComputeAffectedRadiusCm(float InSeverity) const
{
	// A fire front advances into unburnt fuel at a rate of spread the wind sets, so the extent is the
	// distance that front has covered rather than a fraction of a maximum radius. Wind scales the rate
	// linearly, which is the shape of the field models (Rothermel and its simplifications) over the
	// moderate wind band this simulation stays in.
	const float WindFactor = 1.0f + WindSpreadFactorPerMps * EnvironmentWindMps;
	const float FrontSpeedCmPerSec = PeakHeadSpreadCmPerSec * FMath::Clamp(InSeverity, 0.0f, 1.0f) * WindFactor;

	const float ReachCm = InitialRadiusCm + FrontSpeedCmPerSec * static_cast<float>(GetFrontAdvanceSeconds());
	return FMath::Clamp(ReachCm, InitialRadiusCm, MaxRadiusCm);
}

FAeroGroundTruth AAeroFireActor::GetGroundTruthAtLocation(const FVector& WorldLocation) const
{
	FAeroGroundTruth Truth = Super::GetGroundTruthAtLocation(WorldLocation);

	if (Truth.DisasterType == EAeroDisasterType::ForestFire)
	{
		Truth.FireIntensity = Severity;
	}

	return Truth;
}

FAeroEnvironmentalDelta AAeroFireActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;

	if (Phase == EAeroDisasterPhase::Idle || Phase == EAeroDisasterPhase::Terminated)
	{
		return Delta;
	}

	// Heat and combustion products are confined to the burning footprint.
	const float HeatFalloff = RadialFalloff(WorldLocation);
	if (HeatFalloff > 0.0f)
	{
		Delta.TemperatureDeltaC = PeakTemperatureDeltaC * Severity * HeatFalloff;
		Delta.Co2DeltaPpm = PeakCo2DeltaPpm * Severity * HeatFalloff;
	}

	// Smoke drifts well downwind of the flames, so it gets its own, wider footprint.
	const float SmokeRadiusCm = FMath::Max(AffectedRadiusCm * SmokeRadiusMultiplier, 1.0f);
	const float DistanceCm = FVector::Dist2D(WorldLocation, GetFootprintCentre());

	if (DistanceCm <= SmokeRadiusCm)
	{
		const float SmokeFalloff = FMath::Clamp(1.0f - DistanceCm / SmokeRadiusCm, 0.0f, 1.0f);
		Delta.Pm25DeltaUgPerM3 = PeakPm25DeltaUgPerM3 * Severity * SmokeFalloff;
		Delta.VisibilityLossFraction = PeakVisibilityLossFraction * Severity * SmokeFalloff;
	}

	return Delta;
}

float AAeroFireActor::GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const
{
	const float Falloff = RadialFalloff(WorldLocation);
	if (Falloff <= 0.0f)
	{
		return 0.0f;
	}

	// The burning front is hot across most of its footprint and only cools at the rim, so the falloff
	// is flattened rather than linear: a linear ramp makes a fire read as a single hot pixel.
	return PeakSurfaceTemperatureDeltaC * Severity * FMath::Pow(Falloff, 0.6f);
}
