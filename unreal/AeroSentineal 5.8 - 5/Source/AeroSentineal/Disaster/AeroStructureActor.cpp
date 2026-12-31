// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroStructureActor.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Disaster/AeroHazardVisuals.h"

AAeroStructureActor::AAeroStructureActor()
{
	DisasterType = EAeroDisasterType::StructuralDamage;

	// Structural failure escalates over a long time and does not heal, so the recede phase is long and
	// shallow: the building never returns to Normal within one scenario.
	TriggerDurationSimSeconds = 12.0f;
	DevelopDurationSimSeconds = 300.0f;
	PeakDurationSimSeconds = 180.0f;
	RecedeDurationSimSeconds = 3000.0f;

	InitialRadiusCm = 900.0f;
	MaxRadiusCm = 1800.0f;

}

EAeroDamageState AAeroStructureActor::DamageStateForSeverity(float InSeverity)
{
	if (InSeverity < 0.15f)
	{
		return EAeroDamageState::Normal;
	}
	if (InSeverity < 0.40f)
	{
		return EAeroDamageState::Minor;
	}
	if (InSeverity < 0.65f)
	{
		return EAeroDamageState::Moderate;
	}
	if (InSeverity < 0.88f)
	{
		return EAeroDamageState::Severe;
	}
	return EAeroDamageState::Collapse;
}

void AAeroStructureActor::ApplyDisasterState()
{
	DamageState = DamageStateForSeverity(Severity);

	// The building exists before the scenario starts and stays after it ends: an intact building is
	// not something to hide, it is the Normal class of the classification target.
	if (AeroHazard::CanDraw()) DrawHazard();
}

void AAeroStructureActor::DrawHazard()
{
	if (!Parts)
	{
		Parts = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Cube.Cube"), AeroHazard::ELook::Solid);
		Dust = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Puff);
		FRandomStream Random(GetTypeHash(FIntVector(Origin)));
		for (int32 Index = 0; Index < 90; ++Index)
		{
			const double Angle = Random.FRandRange(0.0f, UE_TWO_PI), Out = Random.FRandRange(0.35f, 1.25f);
			Rubble.Add(AeroHazard::OnGround(*GetWorld(), Origin + FVector(FMath::Cos(Angle) * StructureExtentCm.X * 0.62, FMath::Sin(Angle) * StructureExtentCm.Y * 0.68, 0.0) * Out));
		}
	}

	// A wrecked building does not mend itself while the event dies down.
	const float Damage = GetReachedSeverity();
	if (!FMath::IsNearlyEqual(Damage, DrawnSeverity, 0.0005f))
	{
		DrawnSeverity = Damage;
		FRandomStream Paint(GetTypeHash(FIntVector(Origin)) + 5);
		const FLinearColor Walls[] = { FLinearColor(0.55f, 0.42f, 0.30f), FLinearColor(0.42f, 0.52f, 0.47f), FLinearColor(0.58f, 0.52f, 0.40f), FLinearColor(0.38f, 0.45f, 0.56f) };
		const FLinearColor Wall = Walls[Paint.RandHelper(4)], Concrete(0.33f, 0.32f, 0.30f), Glass(0.025f, 0.035f, 0.045f);
		const FVector Size = StructureExtentCm;
		const double High = Size.Z / FMath::Max(Storeys, 1);
		TArray<AeroHazard::FPiece> Pieces;
		const auto Box = [&Pieces](const FTransform& Frame, const FVector& Centre, const FVector& Extent, const FLinearColor& Colour, const FRotator& Turn = FRotator::ZeroRotator)
		{
			Pieces.Add({ FTransform(Turn, Centre, Extent / 100.0) * Frame, Colour });
		};
		// Lean and settling grow with damage; past severe damage the storeys go one after another from the bottom.
		FTransform Frame(FRotator(0.0, 0.0, MaxTiltDegrees * Damage * 0.6), Origin - FVector(0, 0, MaxSettlementCm * Damage * 0.35 + 60.0));
		for (int32 Storey = 0; Storey < Storeys; ++Storey)
		{
			FRandomStream Random(Storey * 41 + 11);
			const double Start = 0.52 + 0.30 * Storey / Storeys;
			const double Crush = FMath::Square(FMath::Clamp((Damage - Start) / 0.16, 0.0, 1.0));
			const double Tall = High * (1.0 - 0.80 * Crush);
			Box(Frame, FVector(0, 0, Tall * 0.5), FVector(Size.X - 70, Size.Y - 70, Tall * 0.96), Glass);
			const double Loose = 26.0 * Crush + 6.0 * Damage;
			for (int32 Pillar = 0; Pillar < 14; ++Pillar)
			{
				const int32 Edge = Pillar % 7;
				const bool bLong = Edge < 5;
				const double Which = Pillar < 7 ? -0.5 : 0.5;
				const FVector Foot = bLong ? FVector((Edge / 4.0 - 0.5) * (Size.X - 40), Which * (Size.Y - 40), Tall * 0.5)
					: FVector(Which * (Size.X - 40), ((Edge - 5) * 0.34 - 0.17) * Size.Y, Tall * 0.5);
				Box(Frame, Foot, FVector(50, 50, Tall), Wall * 0.9f, FRotator(Random.FRandRange(-1.f, 1.f) * Loose, 0, Random.FRandRange(-1.f, 1.f) * Loose));
			}
			for (int32 Panel = 0; Panel < 4; ++Panel)
			{
				// Walls below the windows. Damaged ones tip outward.
				const bool bLong = Panel < 2;
				const double Which = Panel % 2 ? 0.5 : -0.5, Tip = Which * 2.0 * Random.FRandRange(0.3f, 1.0f) * 55.0 * FMath::Max(Damage - 0.45, 0.0);
				Box(Frame, bLong ? FVector(0, Which * Size.Y, Tall * 0.2) : FVector(Which * Size.X, 0, Tall * 0.2),
					bLong ? FVector(Size.X, 25, Tall * 0.42) : FVector(25, Size.Y, Tall * 0.42), Wall, bLong ? FRotator(0, 0, -Tip) : FRotator(-Tip, 0, 0));
			}
			Box(Frame, FVector(0, 0, Tall), FVector(Size.X + 80, Size.Y + 80, 28), Concrete);
			// The next storey stands on this one, shifted and tilted by its collapse.
			Frame = FTransform(FRotator(Random.FRandRange(-9.f, 9.f) * Crush, Random.FRandRange(-7.f, 7.f) * Crush, Random.FRandRange(-11.f, 11.f) * Crush),
				FVector(Random.FRandRange(-130.f, 130.f) * Crush, Random.FRandRange(-130.f, 130.f) * Crush, Tall + 14)) * Frame;
		}
		for (int32 Index = 0; Index < Rubble.Num(); ++Index)
		{
			FRandomStream Random(Index * 23 + 9);
			const float Falls = FMath::Clamp((Damage - Random.FRandRange(0.3f, 0.75f)) / 0.12f, 0.0f, 1.0f);
			const FVector Lands = Rubble[Index], From = FMath::Lerp(Lands, Origin, 0.35) + FVector(0, 0, Size.Z * Random.FRandRange(0.3f, 0.9f));
			const FVector Extent = FVector(Random.FRandRange(30.f, 170.f), Random.FRandRange(30.f, 110.f), Random.FRandRange(15.f, 60.f)) * (Falls > 0.0f ? 1.0f : 0.001f);
			FVector Place = FMath::Lerp(From, Lands, Falls);
			Place.Z = FMath::Lerp(From.Z, Lands.Z + 20.0, FMath::Square(Falls));
			Pieces.Add({ FTransform(FRotator(Falls * 200.0 * Random.FRand(), Index * 47.0, Falls * 40.0 * Random.FRand()), Place, Extent / 100.0), (Index % 3 ? Concrete : Wall) * Random.FRandRange(0.7f, 1.1f) });
		}
		AeroHazard::SetPieces(Parts, Pieces);
	}

	const bool bFalling = Phase == EAeroDisasterPhase::Developing && Damage > 0.35f;
	const double Settled = ElapsedSimSeconds - TriggerDurationSimSeconds - DevelopDurationSimSeconds;
	AeroHazard::FPuffs Puffs;
	Puffs.Count = 34;
	Puffs.Seed = GetTypeHash(FIntVector(Origin)) + 2;
	Puffs.LifeSeconds = 9.0f;
	Puffs.RiseCmPerSec = 90.0f;
	Puffs.Drift = GetWindVelocity() * 0.5;
	Puffs.SizeFromCm = 250.0f;
	Puffs.SizeToCm = 850.0f;
	Puffs.From = FLinearColor(0.20f, 0.18f, 0.155f);
	Puffs.To = FLinearColor(0.26f, 0.245f, 0.225f);
	Puffs.Opacity = Phase == EAeroDisasterPhase::Idle || Settled > 60.0 ? 0.0f : bFalling ? 0.3f * FMath::Clamp((Damage - 0.35f) * 3.0f, 0.0f, 1.0f) : Settled > 0.0 ? 0.3f * FMath::Exp(-Settled / 15.0) : 0.0f;
	if (Dust->IsVisible() != Puffs.Opacity > 0.01f) Dust->SetVisibility(Puffs.Opacity > 0.01f);
	if (Dust->IsVisible()) AeroHazard::SetPuffs(Dust, Puffs, ElapsedSimSeconds, [this](FRandomStream& Random)
	{
		return Origin + FVector(Random.FRandRange(-0.55f, 0.55f) * StructureExtentCm.X, Random.FRandRange(-0.55f, 0.55f) * StructureExtentCm.Y, 80.0);
	});
}

FAeroEnvironmentalDelta AAeroStructureActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	FAeroEnvironmentalDelta Delta;

	const float Falloff = RadialFalloff(WorldLocation);
	if (Falloff <= 0.0f)
	{
		return Delta;
	}

	// Collapse dust only appears once the structure is actually breaking up.
	if (Severity <= 0.15f)
	{
		return Delta;
	}

	Delta.Pm25DeltaUgPerM3 = PeakPm25DeltaUgPerM3 * Severity * Falloff;
	Delta.VisibilityLossFraction = PeakVisibilityLossFraction * Severity * Falloff;

	return Delta;
}
