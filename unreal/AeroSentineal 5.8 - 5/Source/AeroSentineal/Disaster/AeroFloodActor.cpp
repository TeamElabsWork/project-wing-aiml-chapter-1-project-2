// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroFloodActor.h"

#include "Disaster/AeroHazardVisuals.h"
#include "ProceduralMeshComponent.h"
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

}

void AAeroFloodActor::SurveyValley() const
{
	if (!SpillDepth.IsEmpty() || !GetWorld()) return;
	const int32 Count = GridSide * GridSide, Middle = Count / 2;
	SpillDepth.Init(MAX_flt, Count);
	BedZ.Init(0.0f, Count);
	TArray<float> Rise; // of the ground above the level the water surface follows
	Rise.SetNum(Count);
	const FVector2D Grade = GetBedGrade();
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const FVector Offset((Index % GridSide - GridSide / 2) * GridCm, (Index / GridSide - GridSide / 2) * GridCm, 0.0);
		BedZ[Index] = AeroHazard::OnGround(*GetWorld(), Origin + Offset).Z;
		Rise[Index] = BedZ[Index] - Origin.Z - FVector2D::DotProduct(Grade, FVector2D(Offset));
	}
	// Grow outward from the source, always over the lowest rim next.
	TArray<TPair<float, int32>> Rim;
	const auto Lower = [](const TPair<float, int32>& A, const TPair<float, int32>& B) { return A.Key < B.Key; };
	SpillDepth[Middle] = 0.0f;
	Rim.HeapPush(TPair<float, int32>(0.0f, Middle), Lower);
	while (!Rim.IsEmpty())
	{
		TPair<float, int32> Next;
		Rim.HeapPop(Next, Lower);
		if (Next.Key > SpillDepth[Next.Value]) continue;
		const int32 X = Next.Value % GridSide, Y = Next.Value / GridSide;
		for (const FIntPoint Step : { FIntPoint(1, 0), FIntPoint(-1, 0), FIntPoint(0, 1), FIntPoint(0, -1) })
		{
			const int32 NX = X + Step.X, NY = Y + Step.Y;
			if (NX < 0 || NY < 0 || NX >= GridSide || NY >= GridSide) continue;
			const int32 To = NY * GridSide + NX;
			const float Needs = FMath::Max(Next.Key, Rise[To]);
			if (Needs >= SpillDepth[To]) continue;
			SpillDepth[To] = Needs;
			Rim.HeapPush(TPair<float, int32>(Needs, To), Lower);
		}
	}
}

bool AAeroFloodActor::IsReachedByWater(const FVector& WorldLocation) const
{
	SurveyValley();
	const float Depth = GetWaterSurfaceZ() - static_cast<float>(Origin.Z);
	const int32 X = FMath::FloorToInt32((WorldLocation.X - Origin.X) / GridCm) + GridSide / 2;
	const int32 Y = FMath::FloorToInt32((WorldLocation.Y - Origin.Y) / GridCm) + GridSide / 2;
	if (SpillDepth.IsEmpty() || X < 0 || Y < 0 || X + 1 >= GridSide || Y + 1 >= GridSide) return false;
	const int32 Index = Y * GridSide + X;
	return FMath::Min(FMath::Min(SpillDepth[Index], SpillDepth[Index + 1]), FMath::Min(SpillDepth[Index + GridSide], SpillDepth[Index + GridSide + 1])) < Depth;
}

void AAeroFloodActor::DrawHazard()
{
	// The water creeps, so a fifth of a second between updates cannot be seen.
	if (FMath::Abs(ElapsedSimSeconds - DrawnAt) < 0.2) return;
	DrawnAt = ElapsedSimSeconds;
	SurveyValley();
	if (!Water)
	{
		Water = AeroHazard::AddSurface(*this, TEXT("M_AeroHazardWater"));
		Water->SetUsingAbsoluteLocation(true);
		Water->SetWorldLocation(Origin);
	}
	const FVector2D Flow = -GetBedGrade().GetSafeNormal();
	const float Speed = FMath::Clamp(GetBedGrade().Size() * 6.0, 0.25, 2.0);
	const float Depth = GetWaterSurfaceZ() - static_cast<float>(Origin.Z);
	AeroHazard::FSheet Sheet;
	Sheet.Columns = GridSide;
	Sheet.Hidden.Init(true, GridSide * GridSide);
	for (int32 Index = 0; Index < GridSide * GridSide; ++Index)
	{
		const FVector Offset((Index % GridSide - GridSide / 2) * GridCm, (Index / GridSide - GridSide / 2) * GridCm, 0.0);
		const double Surface = GetWaterSurfaceZAt(Origin + Offset);
		const float Stands = static_cast<float>(Surface - BedZ[Index]);
		Sheet.Points.Add(Offset + FVector(0, 0, Surface - Origin.Z));
		// Flow direction and speed, and how deep it is: shallow edges carry foam.
		Sheet.Colours.Add(FLinearColor(Flow.X * 0.5f + 0.5f, Flow.Y * 0.5f + 0.5f, Speed * 0.5f, FMath::Clamp(Stands / 250.0f, 0.0f, 1.0f)));
		Sheet.UV.Add(FVector2D(Offset.X, Offset.Y) / 1000.0);
		if (SpillDepth[Index] < Depth && Offset.Size2D() < AffectedRadiusCm + GridCm) Sheet.Hidden[Index] = false;
	}
	AeroHazard::SetSheet(Water, Sheet);
}

FVector2D AAeroFloodActor::GetBedGrade() const
{
	if (GradedOrigin.Equals(Origin, 1.0) || !GetWorld())
	{
		return BedGrade;
	}
	// Least-squares plane through a ring of ground heights.
	constexpr int32 Count = 12;
	constexpr double RingCm = 4000.0;
	FVector2D Sum = FVector2D::ZeroVector;
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const double Angle = UE_DOUBLE_TWO_PI * Index / Count;
		const FVector Offset(RingCm * FMath::Cos(Angle), RingCm * FMath::Sin(Angle), 0.0);
		FHitResult Ground;
		if (!AAeroHighlandLandscape::TraceTerrain(*GetWorld(), Origin + Offset, Ground))
		{
			return FVector2D::ZeroVector;
		}
		Sum += FVector2D(Offset) * Ground.ImpactPoint.Z;
	}
	Sum *= 2.0 / (Count * RingCm * RingCm);
	BedGrade = Sum.Size() > 0.08 ? Sum : FVector2D::ZeroVector;
	GradedOrigin = Origin;
	return BedGrade;
}

double AAeroFloodActor::GetWaterSurfaceZAt(const FVector& WorldLocation) const
{
	const double Surface = GetWaterSurfaceZ() + FVector2D::DotProduct(GetBedGrade(), FVector2D(WorldLocation - Origin));
	// The front of the flood thins out instead of ending in a wall.
	const double Reach = FMath::Max(static_cast<double>(AffectedRadiusCm), 1.0);
	const double Edge = FMath::Clamp((FVector::Dist2D(WorldLocation, Origin) / Reach - 0.8) / 0.2, 0.0, 1.0);
	return Surface - 1.1 * Edge * Edge * (GetWaterSurfaceZ() - Origin.Z);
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
		float DepthCm = static_cast<float>(GetWaterSurfaceZAt(WorldLocation) - Ground.ImpactPoint.Z);
		if (!GetBedGrade().IsZero())
		{
			// Running water drains out of a hollow on a slope; it cannot stand much deeper than its source.
			DepthCm = FMath::Min(DepthCm, 1.5f * (GetWaterSurfaceZ() - static_cast<float>(Origin.Z)));
		}
		if (DepthCm <= 0.0f || !IsReachedByWater(WorldLocation))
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
