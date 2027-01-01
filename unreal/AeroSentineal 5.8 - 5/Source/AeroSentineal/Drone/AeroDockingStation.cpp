// Copyright AeroSentinel. All Rights Reserved.

#include "Drone/AeroDockingStation.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture2D.h"
#include "GameFramework/PlayerController.h"
#include "Kismet/GameplayStatics.h"
#include "UObject/ConstructorHelpers.h"
#include "Core/AeroLog.h"
#include "Drone/AeroDronePawn.h"
#include "EngineUtils.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "RL/AeroAgentBridgeSubsystem.h"
#include "Sensors/AeroRgbCameraComponent.h"
#include "Sensors/AeroThermalCameraComponent.h"
#include "TimerManager.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroRegionSubsystem.h"

namespace
{
	/**
	 * Where the terrain is painted as road, footpath or stream, none of which has any geometry to trace.
	 * Blender/scripts/build_gangtok_world.py writes the texture: the distance inside each, from -8 to 8 m, over a
	 * square centred on the origin with north up. Only the editor's binaries can read it.
	 */
	class FPaintedWays
	{
	public:
		FPaintedWays()
		{
#if WITH_EDITORONLY_DATA
			auto* Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Game/AeroSentinel/World/Gangtok/T_Gangtok_Ways.T_Gangtok_Ways"));
			if (Texture && Texture->Source.IsValid() && Texture->Source.GetFormat() == TSF_BGRA8
				&& Texture->Source.GetMipData(Pixels, 0))
			{
				Side = Texture->Source.GetSizeX();
			}
#endif
			if (Side == 0) UE_LOG(LogAeroSentinel, Warning, TEXT("The map of roads could not be read; a docking station may stand on one"));
		}

		bool IsNear(const FVector& Position, double Metres) const
		{
			constexpr double HalfWorld = 256000.0;
			const int64 Column = FMath::FloorToInt64((Position.X + HalfWorld) / (2.0 * HalfWorld) * Side);
			const int64 Row = FMath::FloorToInt64((Position.Y + HalfWorld) / (2.0 * HalfWorld) * Side);
			if (Side == 0 || Column < 0 || Row < 0 || Column >= Side || Row >= Side) return false;
			const uint8* Pixel = &Pixels[(Row * Side + Column) * 4];
			return (FMath::Max3(Pixel[0], Pixel[1], Pixel[2]) / 255.0 - 0.5) * 16.0 > -Metres;
		}

	private:
		TArray64<uint8> Pixels;
		int64 Side = 0;
	};

	/** The most level open ground around Centre, at the height of its highest corner, so that no corner is buried. */
	bool FindPadSite(UWorld& World, const AAeroDronePawn& Above, const FPaintedWays& Ways, const FVector& Centre,
		const FVector& Extent, FVector& Site)
	{
		constexpr double Spacing = 1000.0;
		constexpr int32 Reach = 10;
		double Best = TNumericLimits<double>::Max();
		for (int32 X = -Reach; X <= Reach; ++X)
		{
			for (int32 Y = -Reach; Y <= Reach; ++Y)
			{
				const FVector Middle = Centre + FVector(X * Spacing, Y * Spacing, 0.0);
				if (Ways.IsNear(Middle, 6.0)) continue;
				double Low = TNumericLimits<double>::Max(), High = -Low, Highest = -Low;
				bool bOpen = true;
				// The corners of the pad, and of a wider square that must be clear for the rotors.
				for (int32 Point = 0; Point < 8 && bOpen; ++Point)
				{
					const double Scale = Point < 4 ? 1.0 : 1.8;
					const FVector Position = Middle + FVector(Point & 1 ? Extent.X : -Extent.X, Point & 2 ? Extent.Y : -Extent.Y, 0.0) * Scale;
					FHitResult Ground;
					double Top;
					// A roof or a tree on top of the terrain rules the place out.
					bOpen = AAeroHighlandLandscape::TraceTerrain(World, Position, Ground)
						&& Above.FindSurface(Position, Top) && Top - Ground.ImpactPoint.Z < 30.0;
					Highest = FMath::Max(Highest, Ground.ImpactPoint.Z);
					if (Point >= 4) continue;
					Low = FMath::Min(Low, Ground.ImpactPoint.Z);
					High = FMath::Max(High, Ground.ImpactPoint.Z);
				}
				const double Cost = High - Low + 0.01 * FVector::Dist2D(Middle, Centre);
				if (!bOpen || Cost >= Best) continue;
				// Trunks and walls can stand between the corners.
				const FVector Room(1.8 * Extent.X, 1.8 * Extent.Y, 750.0);
				if (!World.OverlapAnyTestByChannel(FVector(Middle.X, Middle.Y, Highest + 50.0 + Room.Z), FQuat::Identity,
					ECC_Visibility, FCollisionShape::MakeBox(Room)))
				{
					Best = Cost;
					Site = FVector(Middle.X, Middle.Y, High + Extent.Z);
				}
			}
		}
		return Best < TNumericLimits<double>::Max();
	}
}

AAeroDockingStation::AAeroDockingStation()
{
	PrimaryActorTick.bCanEverTick = false;

	// The dock is the mission's fixed landmark: the airframe spawns on it, launches from it and
	// returns to it, and the mission never runs without it. Spatially loaded, its World Partition
	// cell only streams in when the viewport happens to look at it, so the pad is missing from the
	// world the drone is flying over.
	SetIsSpatiallyLoaded(false);

	Pad = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Pad"));
	SetRootComponent(Pad);
	Pad->SetMobility(EComponentMobility::Static);
	Pad->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Pad->SetGenerateOverlapEvents(false);
	Pad->SetCastShadow(false);

	// Engine content is referenced, never duplicated: a unit cube scaled to PadExtent.
	// The authored helipad below is preferred when it exists; the cube stays as the fallback so a
	// fresh clone of the project still has a visible, correctly sized deck.
	static ConstructorHelpers::FObjectFinder<UStaticMesh> HelipadFinder(
		TEXT("/Game/AeroSentinel/World/Imported/SM_AeroDockingStation.SM_AeroDockingStation"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> CubeFinder(TEXT("/Engine/BasicShapes/Cube.Cube"));

	if (HelipadFinder.Succeeded())
	{
		Pad->SetStaticMesh(HelipadFinder.Object);
		bPadUsesImportedMesh = true;
	}
	else if (CubeFinder.Succeeded())
	{
		Pad->SetStaticMesh(CubeFinder.Object);
	}

	ApplyPadScale();
}

void AAeroDockingStation::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	ApplyAuthoredPadMesh();
	ApplyPadScale();
}

void AAeroDockingStation::ApplyAuthoredPadMesh()
{
	if (!Pad)
	{
		return;
	}

	// Loaded by path rather than through the constructor: a ConstructorHelpers finder may only run
	// inside a constructor, and the level instance has to be corrected after it has been loaded.
	UStaticMesh* Helipad = LoadObject<UStaticMesh>(nullptr,
		TEXT("/Game/AeroSentinel/World/Imported/SM_AeroDockingStation.SM_AeroDockingStation"));
	if (!Helipad)
	{
		return;
	}

	if (Pad->GetStaticMesh() != Helipad)
	{
		Pad->SetStaticMesh(Helipad);
	}

	bPadUsesImportedMesh = true;
}

void AAeroDockingStation::ApplyPadScale()
{
	if (!Pad)
	{
		return;
	}

	// Decided from the mesh actually on the component, not from bPadUsesImportedMesh: that flag is
	// a plain member, so it is not serialised with the actor and comes back false on every load,
	// which let a stale cube scale (6, 6, 0.4) survive on the level instance and stretch the pad.
	const UStaticMesh* PadMesh = Pad->GetStaticMesh();
	const bool bAuthoredHelipad = PadMesh != nullptr && PadMesh->GetPathName().StartsWith(
		TEXT("/Game/AeroSentinel/World/Imported/SM_AeroDockingStation"));

	bPadUsesImportedMesh = bAuthoredHelipad;

	// The authored helipad is modelled at real size (600 x 600 cm deck, deck top at +PadExtent.Z).
	if (bAuthoredHelipad)
	{
		Pad->SetRelativeScale3D(FVector::OneVector);
		return;
	}

	// The engine cube is 100 cm on a side, so half-extents map to scale as extent / 50.
	Pad->SetRelativeScale3D(FVector(
		FMath::Max(PadExtent.X, 1.0f) / 50.0f,
		FMath::Max(PadExtent.Y, 1.0f) / 50.0f,
		FMath::Max(PadExtent.Z, 1.0f) / 50.0f));
}

void AAeroDockingStation::BeginPlay()
{
	Super::BeginPlay();

	ApplyAuthoredPadMesh();
	ApplyPadScale();

	if (bSpawnDroneOnBeginPlay && !DockedDrone)
	{
		AAeroDronePawn* Drone = SpawnDrone();
		if (Drone && bLaunchMissionOnBeginPlay)
		{
			Drone->BeginMission();
		}
	}

	int32 TrainerPort = 0;
	if (FleetIndex == 0 && StationsInOtherRegions > 0
		&& !FParse::Value(FCommandLine::Get(), TEXT("AeroBridgePort="), TrainerPort))
	{
		// Give the regions a moment to stream in.
		FTimerHandle Timer;
		GetWorldTimerManager().SetTimer(Timer, this, &AAeroDockingStation::OpenOtherRegions, 2.0f);
	}
}

void AAeroDockingStation::OpenOtherRegions()
{
	const auto* Bridge = GetWorld()->GetSubsystem<UAeroAgentBridgeSubsystem>();
	if (Bridge && Bridge->IsInControl()) return; // it places the stations it wants

	for (const AAeroDockingStation* Station : PlaceInRegions(*GetWorld(), StationsInOtherRegions))
	{
		AAeroDronePawn* Drone = Station->DockedDrone;
		// Nobody looks through these cameras here, and two more views per drone would cost most of the frame rate.
		if (auto* Camera = Drone->FindComponentByClass<UAeroRgbCameraComponent>()) Camera->SetSensorEnabled(false);
		if (auto* Camera = Drone->GetThermalCamera()) Camera->SetSensorEnabled(false);
		Drone->BeginMission();
	}
}

AAeroDockingStation* AAeroDockingStation::FindPrimary(const UWorld* World)
{
	if (World)
	{
		for (TActorIterator<AAeroDockingStation> It(World); It; ++It)
		{
			if (It->FleetIndex == 0) return *It;
		}
	}
	return nullptr;
}

void AAeroDockingStation::RemoveFromRegions(UWorld& World)
{
	if (World.bIsTearingDown) return;
	for (TActorIterator<AAeroDockingStation> It(&World); It; ++It)
	{
		if (It->FleetIndex == 0) continue;
		if (IsValid(It->DockedDrone)) It->DockedDrone->Destroy();
		It->Destroy();
	}
}

TArray<AAeroDockingStation*> AAeroDockingStation::PlaceInRegions(UWorld& World, int32 Count)
{
	RemoveFromRegions(World);
	TArray<AAeroDockingStation*> Placed;
	AAeroDockingStation* Primary = FindPrimary(&World);
	const AAeroDronePawn* Lead = AAeroDronePawn::FindPrimary(&World);
	const auto* Regions = World.GetSubsystem<UAeroRegionSubsystem>();
	if (Count < 1 || !Primary || !Lead || !Regions) return Placed;

	TArray<EAeroZoneId> Zones;
	Regions->GetAllZoneIds(Zones);
	Zones.Sort();
	EAeroZoneId Taken;
	float Distance;
	if (Regions->ResolveNearestZone(Primary->GetActorLocation(), Taken, Distance)) Zones.Remove(Taken);
	// The ground does not change, so each site is looked for once.
	TOptional<FPaintedWays> Ways;
	for (const EAeroZoneId Zone : Zones)
	{
		if (Placed.Num() >= Count) break;
		const FString Region = UAeroRegionSubsystem::ZoneIdToName(Zone);
		if (!Primary->RegionSites.Contains(Zone))
		{
			if (!Ways) Ways.Emplace();
			FVector Site;
			if (!FindPadSite(World, *Lead, *Ways, Regions->GetZoneCenter(Zone), Primary->PadExtent, Site))
			{
				UE_LOG(LogAeroSentinel, Warning, TEXT("No open ground for a docking station in %s"), *Region);
				continue;
			}
			Primary->RegionSites.Add(Zone, Site);
		}
		const FTransform Transform(Primary->RegionSites[Zone]);
		auto* Station = World.SpawnActorDeferred<AAeroDockingStation>(Primary->GetClass(), Transform, nullptr, nullptr,
			ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
		if (!Station) continue;
		Station->FleetIndex = Placed.Num() + 1;
		Station->DroneClass = Lead->GetClass();
		Station->PadExtent = Primary->PadExtent;
		Station->bSpawnDroneOnBeginPlay = false;
		Station->bPossessSpawnedDrone = false;
		Station->FinishSpawning(Transform);
		if (!Station->SpawnDrone())
		{
			Station->Destroy();
			continue;
		}
		Placed.Add(Station);
		UE_LOG(LogAeroSentinel, Log, TEXT("Docking station of drone %s placed in %s"), *Station->DockedDrone->GetDroneId(), *Region);
	}
	return Placed;
}

FTransform AAeroDockingStation::GetDroneSpawnTransform() const
{
	const FVector DeckCentre = GetActorLocation() + FVector(0.0f, 0.0f, PadExtent.Z + 5.0f);
	return FTransform(GetActorRotation(), DeckCentre);
}

AAeroDronePawn* AAeroDockingStation::SpawnDrone()
{
	if (DockedDrone)
	{
		return DockedDrone;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		return nullptr;
	}

	// An airframe already placed in the level IS the deployment: adopt it rather than deploying a
	// second one. Two airframes in one training environment interleave two trajectories into the same
	// dataset and give the player two HUDs fighting for one viewport.
	// Stations in other regions have a drone of their own, which files its records under its own ID.
	if (AAeroDronePawn* Existing = FleetIndex == 0 ? AAeroDronePawn::FindPrimary(World) : nullptr)
	{
		DockedDrone = Existing;

		if (bPossessSpawnedDrone)
		{
			if (APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0))
			{
				if (PC->GetPawn() != Existing)
				{
					PC->Possess(Existing);
				}
			}
		}

		UE_LOG(LogAeroSentinel, Log,
			TEXT("Docking station %s adopted the airframe already in the level: %s at %s"),
			*GetName(), *Existing->GetName(), *Existing->GetActorLocation().ToCompactString());

		return Existing;
	}

	TSubclassOf<AAeroDronePawn> ClassToSpawn = DroneClass;
	if (!ClassToSpawn)
	{
		ClassToSpawn = AAeroDronePawn::StaticClass();
	}

	const FTransform SpawnTransform = GetDroneSpawnTransform();

	AAeroDronePawn* Drone = World->SpawnActorDeferred<AAeroDronePawn>(ClassToSpawn, SpawnTransform, this, nullptr,
		ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
	if (!Drone)
	{
		UE_LOG(LogAeroSentinel, Error, TEXT("Docking station %s failed to spawn a drone"), *GetName());
		return nullptr;
	}

	DockedDrone = Drone;
	Drone->FleetIndex = FleetIndex;
	Drone->CruiseAltitude += 1000.0f * FleetIndex; // neighbouring patrols cross at different heights
	Drone->FinishSpawning(SpawnTransform);
	Drone->SetHomeLocation(SpawnTransform.GetLocation());

	if (bPossessSpawnedDrone)
	{
		if (APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0))
		{
			if (PC->GetPawn() != Drone)
			{
				PC->Possess(Drone);
			}
		}
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Docking station %s deployed %s at %s"),
		*GetName(), *Drone->GetName(), *SpawnTransform.GetLocation().ToCompactString());

	return Drone;
}
