// Copyright AeroSentinel. All Rights Reserved.
#include "World/AeroHighlandLandscape.h"
#include "Core/AeroGeoSubsystem.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "HAL/IConsoleManager.h"

#include "Drone/AeroDockingStation.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "LandscapeHeightfieldCollisionComponent.h"
#include "TimerManager.h"
#include "World/AeroRegionSubsystem.h"
#include "World/AeroZoneVolume.h"

namespace
{
	// Shallow surface stores in mm with compressed drainage times for a playable storm exercise.
	constexpr double SlopeCapacity = 1.0, GullyCapacity = 1.2;
	constexpr double SlopeDrainSeconds = 120, GullyDrainSeconds = 240;

	FAutoConsoleCommand SoilStatus(TEXT("aero.Soil"), TEXT("aero.Soil status | slide on | slide off"),
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateLambda(
			[](const TArray<FString>& Args, UWorld* World, FOutputDevice& Out)
			{
				if (auto* Hills = AAeroHighlandLandscape::ForWorld(World)) Hills->SoilCommand(Args, Out);
				else Out.Log(TEXT("Play L_Gangtok with the highland profile enabled."));
			}));
}

AAeroHighlandLandscape* AAeroHighlandLandscape::ForWorld(UWorld* World)
{
	const auto* Geo = World ? World->GetSubsystem<UAeroGeoSubsystem>() : nullptr;
	return Geo && IsValid(Geo->Highlands) ? Geo->Highlands.Get() : nullptr;
}

AAeroHighlandLandscape::AAeroHighlandLandscape()
{
	PrimaryActorTick.bCanEverTick = false;
}

bool AAeroHighlandLandscape::TraceTerrain(UWorld& World, const FVector& Position, FHitResult& Hit)
{
	TArray<FHitResult> Hits;
	const FVector Vertical(0, 0, 300000);
	World.LineTraceMultiByObjectType(Hits, Position + Vertical, Position - Vertical,
		FCollisionObjectQueryParams(ECC_WorldStatic));
	for (const FHitResult& Candidate : Hits)
	{
		const UPrimitiveComponent* Component = Candidate.GetComponent();
		if (Cast<ULandscapeHeightfieldCollisionComponent>(Component)
			|| (Component && Component->ComponentHasTag(TEXT("AeroTerrain"))))
		{
			Hit = Candidate;
			return true;
		}
	}
	return false;
}

void AAeroHighlandLandscape::BeginPlay()
{
	Super::BeginPlay();
	FindPlots();
}

bool AAeroHighlandLandscape::FindPlot(int32 Index, FHitResult& Centre) const
{
	UWorld* World = GetWorld();
	FVector Anchor;
	if (Index == 0)
	{
		const auto* Dock = AAeroDockingStation::FindPrimary(World);
		if (!Dock) return false;
		Anchor = Dock->GetActorLocation();
	}
	else
	{
		const auto* Regions = World->GetSubsystem<UAeroRegionSubsystem>();
		const auto* Hill = Regions ? Regions->GetZoneVolume(EAeroZoneId::Hilly) : nullptr;
		if (!Hill) return false;
		Anchor = Hill->GetZoneCenter();
	}
	// Prefer a slope near the landmark. Keep the plot clear of the pad and the flight corridor.
	double BestSlope = -1;
	for (int32 N = 0; N < 6; ++N)
	{
		const double Angle = N * PI / 3;
		const FVector Site = Anchor + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0) * 9500;
		FHitResult Hit;
		if (TraceTerrain(*World, Site, Hit) && Hit.ImpactNormal.SizeSquared2D() > BestSlope)
		{
			BestSlope = Hit.ImpactNormal.SizeSquared2D();
			Centre = Hit;
		}
	}
	return BestSlope >= 0;
}

void AAeroHighlandLandscape::FindPlots()
{
	bool bWaiting = false;
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(Plots); ++Index)
	{
		FSoilPlot& Plot = Plots[Index];
		if (!Plot.Uphill.IsZero()) continue;
		FHitResult Centre;
		if (!FindPlot(Index, Centre))
		{
			bWaiting = true;
			continue;
		}
		Plot.Centre = Centre.ImpactPoint;
		Plot.Uphill = -Centre.ImpactNormal.GetSafeNormal2D();
		if (Plot.Uphill.IsNearlyZero()) Plot.Uphill = FVector::ForwardVector;
	}
	// The dock and zones may begin play after this actor.
	if (bWaiting) GetWorldTimerManager().SetTimer(PlotTimer, this, &AAeroHighlandLandscape::FindPlots, 0.16f, false);
}

void AAeroHighlandLandscape::ResetSurfaceWater()
{
	SlopeWaterMm = GullyWaterMm = SaturatedSeconds = NextSlideCheck = 0;
	bSlideTriggered = false;
}

void AAeroHighlandLandscape::AdvanceSurfaceWater(double RainMmH, double Seconds)
{
	const double RainMm = FMath::Max(0.0, RainMmH) * Seconds / 3600.0;
	const double Drain = SlopeWaterMm * (1 - FMath::Exp(-Seconds / SlopeDrainSeconds));
	const double NewSlope = SlopeWaterMm + 0.75 * RainMm - Drain;
	SlopeWaterMm = FMath::Clamp(NewSlope, 0.0, SlopeCapacity);
	// The narrower channel receives its own rain, hillslope runoff, drainage and overflow.
	GullyWaterMm = FMath::Clamp(GullyWaterMm * FMath::Exp(-Seconds / GullyDrainSeconds)
		+ 1.25 * RainMm + Drain + FMath::Max(0.0, NewSlope - SlopeCapacity), 0.0, GullyCapacity);
	if (SlopeWaterMm < 0.10) bSlideTriggered = false;
	SaturatedSeconds = bSlideEnabled && SlopeWaterMm >= 0.25 ? SaturatedSeconds + Seconds : 0;
	NextSlideCheck -= Seconds;
	if (!bSlideTriggered && SaturatedSeconds >= 12 && NextSlideCheck <= 0)
	{
		NextSlideCheck = 2;
		if (!Plots[1].Uphill.IsZero())
		{
			if (auto* Disasters = GetWorld()->GetSubsystem<UAeroDisasterSubsystem>())
				bSlideTriggered = Disasters->StartRainLandslide(Plots[1].Centre);
		}
	}
}

bool AAeroHighlandLandscape::SampleSurfaceWater(const FVector& Site, bool& bGully, double& StoredMm, double& Wetness) const
{
	bGully = false;
	bool bInPlot = false;
	for (int32 I = 0; I < 2; ++I)
	{
		const auto& Plot = Plots[I];
		if (Plot.Uphill.IsZero()) continue;
		const FVector Delta = Site - Plot.Centre;
		const double Lane = FVector::DotProduct(Delta, FVector(-Plot.Uphill.Y, Plot.Uphill.X, 0));
		const double Offset = FVector::DotProduct(Delta, Plot.Uphill) - 240 * FMath::Sin(Lane / 2000 + I);
		if (FMath::Abs(Lane) > 3550 || FMath::Abs(Offset) > 2700) continue;
		bInPlot = true;
		bGully = FMath::Abs(Lane - 450 * FMath::Sin((Offset / 365 + 7) * 0.3)) < 280;
		break;
	}
	if (!bInPlot)
	{
		const auto* Regions = GetWorld()->GetSubsystem<UAeroRegionSubsystem>();
		if (!Regions || !Regions->GetZoneBounds(EAeroZoneId::Hilly).IsInsideXY(Site)) return false;
	}
	StoredMm = bGully ? GullyWaterMm : SlopeWaterMm;
	Wetness = StoredMm / (bGully ? GullyCapacity : SlopeCapacity);
	return true;
}

void AAeroHighlandLandscape::SoilCommand(const TArray<FString>& Args, FOutputDevice& Out)
{
	if (Args.Num() == 2 && Args[0] == TEXT("slide") && (Args[1] == TEXT("on") || Args[1] == TEXT("off")))
	{
		bSlideEnabled = Args[1] == TEXT("on");
		if (!bSlideEnabled) SaturatedSeconds = 0;
	}
	else if (!Args.IsEmpty() && !(Args.Num() == 1 && Args[0] == TEXT("status")))
	{
		Out.Log(TEXT("Use aero.Soil status | slide on | slide off"));
		return;
	}
	const auto* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>();
	Out.Logf(TEXT("Soil at %.1f sim s: slope %.4f mm, gully %.4f mm; slide %s, triggered %s."),
		Clock ? Clock->GetSimulationSeconds() : 0.0, SlopeWaterMm, GullyWaterMm,
		bSlideEnabled ? TEXT("on") : TEXT("off"), bSlideTriggered ? TEXT("yes") : TEXT("no"));
}
