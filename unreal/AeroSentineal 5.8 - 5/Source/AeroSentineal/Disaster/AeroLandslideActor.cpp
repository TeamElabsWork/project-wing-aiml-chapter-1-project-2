// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroLandslideActor.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "ProceduralMeshComponent.h"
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
	FVector Front = Origin + Direction * GetFrontCm();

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

float AAeroLandslideActor::ComputeAffectedRadiusCm(float InSeverity) const
{
	// What came down stays down while the event dies away.
	return Super::ComputeAffectedRadiusCm(FMath::Max(InSeverity, GetReachedSeverity()));
}

double AAeroLandslideActor::GetFrontCm() const
{
	return ComputeRunoutDistanceCm() * SlideDirection.GetSafeNormal().Size2D() * GetReachedSeverity();
}

void AAeroLandslideActor::SurveyTrack() const
{
	if (!TrackZ.IsEmpty()) return;
	TrackLength = ComputeRunoutDistanceCm() * PeakSeverity + 0.8 * MaxRadiusCm;
	TrackZ.SetNum(TrackRows * TrackColumns);
	const FVector Down = SlideDirection.GetSafeNormal2D(), Side(-Down.Y, Down.X, 0.0);
	for (int32 Row = 0; Row < TrackRows; ++Row)
	{
		for (int32 Column = 0; Column < TrackColumns; ++Column)
		{
			const FVector Place = Origin + Down * (TrackLength * Row / (TrackRows - 1) - 600.0)
				+ Side * (MaxRadiusCm * (2.0 * Column / (TrackColumns - 1) - 1.0));
			TrackZ[Row * TrackColumns + Column] = AeroHazard::OnGround(*GetWorld(), Place).Z;
		}
	}
}

FVector AAeroLandslideActor::TrackPoint(double Along, double Across) const
{
	SurveyTrack();
	const double Row = FMath::Clamp((Along + 600.0) / TrackLength * (TrackRows - 1), 0.0, TrackRows - 1.001);
	const double Column = FMath::Clamp((Across / MaxRadiusCm + 1.0) * 0.5 * (TrackColumns - 1), 0.0, TrackColumns - 1.001);
	const int32 R = static_cast<int32>(Row), C = static_cast<int32>(Column);
	const auto Z = [this](int32 AtRow, int32 AtColumn) { return static_cast<double>(TrackZ[AtRow * TrackColumns + AtColumn]); };
	const FVector Down = SlideDirection.GetSafeNormal2D(), Side(-Down.Y, Down.X, 0.0);
	FVector Point = Origin + Down * Along + Side * Across;
	Point.Z = FMath::Lerp(FMath::Lerp(Z(R, C), Z(R, C + 1), Column - C), FMath::Lerp(Z(R + 1, C), Z(R + 1, C + 1), Column - C), Row - R);
	return Point;
}

double AAeroLandslideActor::TrackHalfWidth(double Along) const
{
	const double Toe = FMath::Clamp(Along / FMath::Max(static_cast<double>(ComputeRunoutDistanceCm()), 1.0), 0.0, 1.0);
	const double Ragged = 1.0 + 0.16 * FMath::PerlinNoise1D(Along / 900.0 + Origin.X * 0.001);
	return AffectedRadiusCm * (0.32 + 0.42 * Toe * Toe) * Ragged;
}

double AAeroLandslideActor::SheetDepth(double Along, double Across) const
{
	const double Front = GetFrontCm(), Nose = 0.45 * AffectedRadiusCm;
	const double Edge = FMath::Abs(Across) / FMath::Max(TrackHalfWidth(Along), 1.0);
	const double End = Along > Front ? (Along - Front) / Nose : 0.0, Start = Along < -400.0 ? 1.0 : 0.0;
	if (Edge >= 1.0 || End >= 1.0 || Start > 0.0) return -60.0;
	const double Pile = DebrisHeightCm * (0.35 + 0.65 * GetReachedSeverity()) * FMath::Exp(-FMath::Square((Along - Front) / (0.6 * AffectedRadiusCm)));
	const double Lumps = 0.75 + 0.5 * FMath::PerlinNoise2D(FVector2D(Along, Across) / 330.0);
	return ((45.0 + Pile) * Lumps) * (1.0 - FMath::Pow(Edge, 3.0)) * (1.0 - End * End) * GetTraceStrength() + 14.0;
}

bool AAeroLandslideActor::GetTrackPosition(const FVector& WorldLocation, double& Along, double& Across) const
{
	const FVector Down = SlideDirection.GetSafeNormal2D(), Local = WorldLocation - Origin;
	Along = FVector::DotProduct(Local, Down);
	Across = FVector::DotProduct(Local, FVector(-Down.Y, Down.X, 0.0));
	return !Down.IsNearlyZero();
}

FAeroGroundTruth AAeroLandslideActor::GetGroundTruthAtLocation(const FVector& WorldLocation) const
{
	// The slide is the ground it covers, from the scar down to the toe, rather than a circle around its front.
	double Along, Across;
	if (AffectedRadiusCm <= 0.0f || !GetTrackPosition(WorldLocation, Along, Across) || SheetDepth(Along, Across) < 0.0) return FAeroGroundTruth();
	FAeroGroundTruth Truth;
	Truth.DisasterType = DisasterType;
	Truth.DisasterPhase = Phase;
	Truth.InstanceId = InstanceId;
	Truth.Severity = Severity;
	Truth.DistanceToOriginCm = FVector::Dist2D(WorldLocation, GetFootprintCentre());
	Truth.AffectedRadiusCm = AffectedRadiusCm;
	return Truth;
}

void AAeroLandslideActor::ChangeWorld(bool bActive)
{
	if (!bActive)
	{
		if (Trees.IsTaken()) Trees.GiveBack();
		return;
	}
	if (Trees.IsTaken()) return;
	// Everything that will stand in the way of the full slide.
	const double Runout = ComputeRunoutDistanceCm() * PeakSeverity, Widest = 0.74 * FMath::Lerp(InitialRadiusCm, MaxRadiusCm, PeakSeverity);
	Trees.Take(*this, [this, Runout, Widest](const FVector& Tree)
	{
		double Along, Across;
		if (!GetTrackPosition(Tree, Along, Across) || Along < -300.0 || Along > Runout) return false;
		const double Toe = Along / FMath::Max(Runout, 1.0);
		return FMath::Abs(Across) < Widest * (0.43 + 0.57 * Toe * Toe);
	});
}

void AAeroLandslideActor::DrawHazard()
{
	if (!Sheet)
	{
		Sheet = AeroHazard::AddSurface(*this, SheetMaterial);
		Sheet->SetUsingAbsoluteLocation(true);
		Sheet->SetWorldLocation(Origin);
		Rocks = AeroHazard::AddPieces(*this, TEXT("/Game/AeroSentinel/World/Gangtok/SM_Gangtok_Boulder.SM_Gangtok_Boulder"), AeroHazard::ELook::Solid);
		Cloud = AeroHazard::AddPieces(*this, TEXT("/Engine/BasicShapes/Sphere.Sphere"), AeroHazard::ELook::Puff);
	}
	const double Front = GetFrontCm();
	const FVector Down = SlideDirection.GetSafeNormal2D(), Side(-Down.Y, Down.X, 0.0);

	// Earth or snow: a bare scar behind, a pile at the front.
	constexpr int32 Rows = 72, Columns = 17;
	AeroHazard::FSheet Shape;
	Shape.Columns = Columns;
	for (int32 Row = 0; Row < Rows; ++Row)
	{
		const double Along = -500.0 + (Front + 0.5 * AffectedRadiusCm + 500.0) * Row / (Rows - 1);
		for (int32 Column = 0; Column < Columns; ++Column)
		{
			const double Across = 1.05 * TrackHalfWidth(Along) * (2.0 * Column / (Columns - 1) - 1.0);
			Shape.Points.Add(TrackPoint(Along, Across) + FVector(0, 0, SheetDepth(Along, Across)) - Origin);
			// The surface pattern moves with the material.
			Shape.UV.Add(FVector2D((Along - 0.8 * Front) / 700.0, Across / 700.0));
			Shape.Colours.Add(SheetColour);
		}
	}
	AeroHazard::SetSheet(Sheet, Shape);

	TArray<AeroHazard::FPiece> Pieces;
	for (int32 Index = 0; Index < RockCount; ++Index)
	{
		FRandomStream Random(Index * 101 + 13);
		const double Along = Front * FMath::Pow(Random.FRand(), 0.45f) + 0.3 * AffectedRadiusCm * (Random.FRand() - 0.35);
		const double Across = 0.9 * TrackHalfWidth(Along) * Random.FRandRange(-1.0f, 1.0f);
		const float Size = FMath::Lerp(0.5f, 2.6f, FMath::Pow(Random.FRand(), 3.0f)) * FMath::Clamp(Front / 900.0, 0.05, 1.0) * GetTraceStrength();
		const FVector Place = TrackPoint(Along, Across) + FVector(0, 0, FMath::Max(SheetDepth(Along, Across), 0.0) + 25.0 * Size);
		const FQuat Roll(Side, Along / (90.0 * FMath::Max(Size, 0.2f)) + Index);
		Pieces.Add({ FTransform(Roll, Place, FVector(Size)), RockColour * Random.FRandRange(0.7f, 1.25f) });
	}
	AeroHazard::SetPieces(Rocks, Pieces);

	Trees.Draw([&](const FAeroTakenTrees::FTree& Tree, int32 Index)
	{
		double Along, Across;
		GetTrackPosition(Tree.Transform.GetLocation(), Along, Across);
		const double Passed = Front + 0.2 * AffectedRadiusCm - Along;
		if (Passed <= 0.0 || FMath::Abs(Across) > TrackHalfWidth(Along)) return Tree.Transform;
		// Knocked over downhill, then carried along on top of the slide.
		FRandomStream Random(Index * 29 + 5);
		const double Fall = FMath::Clamp(Passed / 700.0, 0.0, 1.0);
		const double Ride = Along + Passed * Random.FRandRange(0.25f, 0.9f) * Fall;
		FTransform Moved = Tree.Transform;
		Moved.SetLocation(TrackPoint(Ride, Across) + FVector(0, 0, FMath::Max(SheetDepth(Ride, Across), 0.0)));
		const FVector Axis = (Side + Down * Random.FRandRange(-0.6f, 0.6f)).GetSafeNormal();
		Moved.SetRotation(FQuat(Axis, Fall * FMath::DegreesToRadians(Random.FRandRange(72.0f, 96.0f))) * Moved.GetRotation());
		Moved.SetScale3D(Moved.GetScale3D() * GetTraceStrength());
		return Moved;
	});

	const bool bMoving = Phase == EAeroDisasterPhase::Triggered || Phase == EAeroDisasterPhase::Developing;
	const double Settled = ElapsedSimSeconds - TriggerDurationSimSeconds - DevelopDurationSimSeconds;
	const float Billow = bMoving ? FMath::Clamp(0.3f + 3.0f * Severity, 0.0f, 1.0f) : FMath::Exp(-FMath::Max(Settled, 0.0) / 14.0);
	AeroHazard::FPuffs Puffs;
	Puffs.Count = 90;
	Puffs.Seed = GetTypeHash(FIntVector(Origin));
	Puffs.LifeSeconds = 8.0f;
	Puffs.RiseCmPerSec = 140.0f;
	Puffs.Drift = GetWindVelocity() * 0.45 + Down * (bMoving ? 260.0 : 0.0);
	Puffs.SizeFromCm = 0.25f * CloudSizeCm;
	Puffs.SizeToCm = CloudSizeCm;
	Puffs.From = CloudFrom;
	Puffs.To = CloudTo;
	Puffs.Opacity = CloudOpacity * Billow;
	AeroHazard::SetPuffs(Cloud, Puffs, ElapsedSimSeconds, [this, Front](FRandomStream& Random)
	{
		const double Along = Front + AffectedRadiusCm * (0.3 - 1.1 * FMath::Square(Random.FRand()));
		return TrackPoint(Along, TrackHalfWidth(Along) * Random.FRandRange(-1.0f, 1.0f)) + FVector(0, 0, 120);
	});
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
