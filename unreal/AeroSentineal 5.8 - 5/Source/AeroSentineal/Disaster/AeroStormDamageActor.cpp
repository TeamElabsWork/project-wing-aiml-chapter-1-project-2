// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroStormDamageActor.h"

#include "Components/InstancedStaticMeshComponent.h"

AAeroStormDamageActor::AAeroStormDamageActor()
{
	DisasterType = EAeroDisasterType::StormDamage;
	TriggerDurationSimSeconds = 5.0f;
	DevelopDurationSimSeconds = 35.0f;
	PeakDurationSimSeconds = 90.0f;
	RecedeDurationSimSeconds = 300.0f;
	InitialRadiusCm = 900.0f;
	MaxRadiusCm = 5500.0f;
}

float AAeroStormDamageActor::ComputeAffectedRadiusCm(float InSeverity) const
{
	// Fallen trees stay down after the wind has gone.
	return Super::ComputeAffectedRadiusCm(FMath::Max(InSeverity, GetReachedSeverity()));
}

void AAeroStormDamageActor::ChangeWorld(bool bActive)
{
	if (!bActive)
	{
		if (Trees.IsTaken()) Trees.GiveBack();
		return;
	}
	if (Trees.IsTaken()) return;
	const double Reach = FMath::Lerp(InitialRadiusCm, MaxRadiusCm, PeakSeverity);
	Trees.Take(*this, [this, Reach](const FVector& Tree)
	{
		// Some always stay standing.
		return FVector::Dist2D(Tree, Origin) < Reach && FRandomStream(GetTypeHash(FIntVector(Tree))).FRand() < 0.82f;
	});
}

void AAeroStormDamageActor::DrawHazard()
{
	if (!Debris)
	{
		Debris = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Cube.Cube"), AeroHazard::ELook::Solid);
		Blast = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Puff);
		FRandomStream Random(GetTypeHash(FIntVector(Origin)));
		for (int32 Index = 0; Index < 150; ++Index)
		{
			const double Angle = Random.FRandRange(0.0f, UE_TWO_PI), Out = FMath::Sqrt(Random.FRand()) * FMath::Lerp(InitialRadiusCm, MaxRadiusCm, PeakSeverity);
			Litter.Add(AeroHazard::OnGround(*GetWorld(), Origin + Out * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0)));
		}
	}

	Trees.Draw([this](const FAeroTakenTrees::FTree& Tree, int32 Index)
	{
		FRandomStream Random(Index * 37 + 1);
		const FVector Foot = Tree.Transform.GetLocation();
		FVector Outward = (Foot - Origin).GetSafeNormal2D();
		Outward = Outward.RotateAngleAxis(Random.FRandRange(-22.0f, 22.0f), FVector::UpVector);
		// Falls when the outburst arrives, faster and faster like any falling pole.
		const float Needs = (FVector::Dist2D(Foot, Origin) - InitialRadiusCm) / (MaxRadiusCm - InitialRadiusCm);
		const double Since = ElapsedSimSeconds - GetSecondsToSeverity(FMath::Max(Needs, 0.0f) / FMath::Max(PeakSeverity, 0.1f)) - Random.FRandRange(0.0f, 2.0f);
		const double Fall = FMath::Square(FMath::Clamp(Since / 2.4, 0.0, 1.0));
		const double Sway = Since < 0.0 ? 0.06 * FMath::Sin(ElapsedSimSeconds * 3.0 + Index) * FMath::Clamp(1.0 + Since / 8.0, 0.0, 1.0) : 0.0;
		FTransform Moved = Tree.Transform;
		const FVector Axis = FVector::CrossProduct(FVector::UpVector, Outward);
		Moved.SetRotation(FQuat(Axis, Fall * FMath::DegreesToRadians(Random.FRandRange(74.0f, 90.0f)) + Sway) * Moved.GetRotation());
		Moved.AddToTranslation(FVector(0, 0, 40.0 * Fall));
		return Moved;
	});

	const bool bBlowing = Phase != EAeroDisasterPhase::Receding;
	const double Reach = AffectedRadiusCm;
	TArray<AeroHazard::FPiece> Pieces;
	for (int32 Index = 0; Index < Litter.Num(); ++Index)
	{
		FRandomStream Random(Index * 53 + 2);
		const FVector Extent(Random.FRandRange(60.f, 260.f), Random.FRandRange(10.f, 28.f), Random.FRandRange(10.f, 28.f));
		const FLinearColor Colour = Random.FRand() < 0.5f ? FLinearColor(0.10f, 0.065f, 0.035f) : FLinearColor(0.055f, 0.085f, 0.03f);
		if (Index % 2 && bBlowing)
		{
			// Branches in flight, whirled outward.
			const double Turn = ElapsedSimSeconds * Random.FRandRange(0.2f, 0.45f) + Random.FRand();
			const double Age = Turn - FMath::FloorToDouble(Turn), Angle = Random.FRandRange(0.0f, UE_TWO_PI) + Age * 2.2;
			const FVector Place = Origin + Reach * Age * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0)
				+ FVector(0, 0, Litter[Index].Z - Origin.Z + 1500.0 * Age * (1.0 - Age) * 4.0 * Random.FRandRange(0.4f, 1.0f));
			Pieces.Add({ FTransform(FRotator(Age * 900.0, Angle * 57.3, Age * 700.0), Place, Extent / 100.0 * FMath::Clamp(Severity * 3.0f, 0.001f, 1.0f)), Colour });
		}
		else
		{
			const bool bDown = FVector::Dist2D(Litter[Index], Origin) < Reach * SeverityFraction / FMath::Max(SeverityFraction, 0.3f);
			Pieces.Add({ FTransform(FRotator(0.0, Index * 61.0, 0.0), Litter[Index] + FVector(0, 0, 15), Extent / 100.0 * (bDown ? GetTraceStrength() : 0.001f)), Colour });
		}
	}
	AeroHazard::SetPieces(Debris, Pieces);

	AeroHazard::FPuffs Puffs;
	Puffs.Count = 80;
	Puffs.Seed = GetTypeHash(FIntVector(Origin)) + 3;
	Puffs.LifeSeconds = 5.0f;
	Puffs.RiseCmPerSec = 60.0f;
	Puffs.Drift = GetWindVelocity() * 0.4;
	Puffs.SizeFromCm = 400.0f;
	Puffs.SizeToCm = 1100.0f;
	Puffs.From = FLinearColor(0.16f, 0.15f, 0.13f);
	Puffs.To = FLinearColor(0.22f, 0.22f, 0.22f);
	Puffs.Opacity = 0.16f * (bBlowing ? FMath::Clamp(Severity * 2.0f, 0.0f, 1.0f) : FMath::Max(1.0f - 8.0f * (1.0f - SeverityFraction), 0.0f));
	AeroHazard::SetPuffs(Blast, Puffs, ElapsedSimSeconds, [this, Reach](FRandomStream& Random)
	{
		const FVector& Place = Litter[Random.RandHelper(Litter.Num())];
		return Origin + (Place - Origin) * FMath::Min(1.0, Reach / FMath::Max(FVector::Dist2D(Place, Origin), 1.0)) + FVector(0, 0, 80);
	});
}

FAeroEnvironmentalDelta AAeroStormDamageActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;
	const float Strength = Severity * RadialFalloff(WorldLocation);
	Delta.TemperatureDeltaC = -PeakCoolingCelsius * Strength;
	Delta.Pm25DeltaUgPerM3 = PeakPm25DeltaUgPerM3 * Strength;
	Delta.VisibilityLossFraction = 0.35f * Strength;
	return Delta;
}
