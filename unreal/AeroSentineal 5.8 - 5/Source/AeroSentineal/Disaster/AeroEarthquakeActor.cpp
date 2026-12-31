// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroEarthquakeActor.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Disaster/AeroHazardVisuals.h"
#include "ProceduralMeshComponent.h"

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

void AAeroEarthquakeActor::DrawHazard()
{
	constexpr double StepCm = 300.0;
	if (!Ground)
	{
		Ground = AeroHazard::AddSurface(*this, TEXT("M_AeroHazardEarth"));
		Ground->SetUsingAbsoluteLocation(true);
		Ground->SetWorldLocation(Origin);
		Loose = AeroHazard::AddPieces(*this, TEXT("/Game/AeroSentinel/World/Gangtok/SM_Gangtok_Boulder.SM_Gangtok_Boulder"), AeroHazard::ELook::Solid);
		Dust = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Puff);
		FRandomStream Random(GetTypeHash(FIntVector(Origin)));
		const float Longest = ComputeAffectedRadiusCm(PeakSeverity) * 0.9f;
		for (int32 Index = 0; Index < 7; ++Index)
		{
			FCrack& Crack = Cracks.AddDefaulted_GetRef();
			Crack.Width = Random.FRandRange(260.0f, 620.0f);
			double Heading = UE_DOUBLE_TWO_PI * (Index + Random.FRandRange(-0.3f, 0.3f)) / 7.0;
			const double Bend = Random.FRandRange(-0.03f, 0.03f);
			FVector At = Origin;
			for (double Length = 0.0; Length < Longest * (0.55 + 0.45 * Random.FRand()); Length += StepCm)
			{
				Heading += Bend + Random.FRandRange(-0.22f, 0.22f);
				const FVector Along(FMath::Cos(Heading), FMath::Sin(Heading), 0.0), Across(-Along.Y, Along.X, 0.0);
				Crack.Left.Add(AeroHazard::OnGround(*GetWorld(), At - Across * Crack.Width));
				Crack.Middle.Add(AeroHazard::OnGround(*GetWorld(), At));
				Crack.Right.Add(AeroHazard::OnGround(*GetWorld(), At + Across * Crack.Width));
				if (Random.FRand() < 0.3f) Rocks.Add(AeroHazard::OnGround(*GetWorld(), At + Across * Random.FRandRange(-700.0f, 700.0f)));
				At += Along * StepCm;
			}
		}
	}

	const float Reached = GetReachedSeverity(), Trace = GetTraceStrength();
	const float Reach = ComputeAffectedRadiusCm(Reached);
	if (!FMath::IsNearlyEqual(Reach, DrawnReach, 20.0f) || !FMath::IsNearlyEqual(Trace, DrawnTrace, 0.02f))
	{
		DrawnReach = Reach;
		DrawnTrace = Trace;
		for (int32 Index = 0; Index < Cracks.Num(); ++Index)
		{
			const FCrack& Crack = Cracks[Index];
			AeroHazard::FSheet Sheet;
			Sheet.Columns = 7;
			for (int32 Row = 0; Row < Crack.Middle.Num(); ++Row)
			{
				// Opens as the rupture passes, widest near the epicentre.
				const float Open = FMath::Clamp((Reach - Row * StepCm) / 2500.0f, 0.0f, 1.0f) * (1.0f - 0.7f * Row / Crack.Middle.Num()) * Trace;
				const FVector Up(0, 0, 45.0 * Open + 12.0), Down(0, 0, -400.0);
				const FVector M = Crack.Middle[Row], L = FMath::Lerp(M, Crack.Left[Row], Open), R = FMath::Lerp(M, Crack.Right[Row], Open);
				const FVector Hide = Open > 0.02f ? FVector::ZeroVector : Down;
				const FVector Floor(0, 0, 16);
				Sheet.Points.Append({ L - Origin + Hide, FMath::Lerp(L, M, 0.35) - Origin + Up + Hide, FMath::Lerp(L, M, 0.5) - Origin + Floor + Hide, M - Origin + Floor + Hide,
					FMath::Lerp(R, M, 0.5) - Origin + Floor + Hide, FMath::Lerp(R, M, 0.35) - Origin + Up + Hide, R - Origin + Hide });
				const FLinearColor Soil(0.17f, 0.115f, 0.07f, 1.0f), Deep(0.004f, 0.003f, 0.0025f, 0.0f);
				Sheet.Colours.Append({ Soil * 0.8f, Soil, Deep, Deep, Deep, Soil, Soil * 0.8f });
				for (int32 Column = 0; Column < 7; ++Column) Sheet.UV.Add(FVector2D(Column * 0.2, Row * 0.5));
			}
			AeroHazard::SetSheet(Ground, Sheet, Index);
			Ground->SetMaterial(Index, Ground->GetMaterial(0));
		}
	}

	// Loose rock jumps while the ground shakes and lies still afterwards.
	const bool bShaking = Phase == EAeroDisasterPhase::Developing || Phase == EAeroDisasterPhase::Peak || Phase == EAeroDisasterPhase::Triggered;
	TArray<AeroHazard::FPiece> Pieces;
	for (int32 Index = 0; Index < Rocks.Num(); ++Index)
	{
		FRandomStream Random(Index * 17 + 3);
		const float Size = Random.FRandRange(0.35f, 1.3f) * (FVector::Dist2D(Rocks[Index], Origin) < Reach ? Trace : 0.001f);
		const float Hop = bShaking ? 55.0f * Severity * FMath::Abs(FMath::Sin(ElapsedSimSeconds * Random.FRandRange(7.0f, 12.0f) + Index)) : 0.0f;
		Pieces.Add({ FTransform(FRotator(Hop, Index * 57.0, Hop * 0.6), Rocks[Index] + FVector(0, 0, Hop), FVector(Size)), FLinearColor(0.20f, 0.17f, 0.14f) });
	}
	AeroHazard::SetPieces(Loose, Pieces);

	AeroHazard::FPuffs Puffs;
	Puffs.Count = 90;
	Puffs.Seed = GetTypeHash(FIntVector(Origin)) + 1;
	Puffs.LifeSeconds = 11.0f;
	Puffs.RiseCmPerSec = 110.0f;
	Puffs.Drift = GetWindVelocity() * 0.5;
	Puffs.SizeFromCm = 300.0f;
	Puffs.SizeToCm = 1700.0f;
	Puffs.From = FLinearColor(0.17f, 0.13f, 0.09f);
	Puffs.To = FLinearColor(0.23f, 0.20f, 0.165f);
	Puffs.Opacity = bShaking ? 0.4f * FMath::Clamp(Severity * 1.5f, 0.0f, 1.0f) : 0.4f * FMath::Max(1.0f - 5.0f * (1.0f - SeverityFraction), 0.0f);
	AeroHazard::SetPuffs(Dust, Puffs, ElapsedSimSeconds, [this, Reach](FRandomStream& Random)
	{
		const FCrack& Crack = Cracks[Random.RandHelper(Cracks.Num())];
		const int32 Rows = FMath::Clamp(FMath::FloorToInt32(Reach / StepCm), 1, Crack.Middle.Num());
		return Crack.Middle[Random.RandHelper(Rows)] + FVector(0, 0, 60);
	});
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
