// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Core/AeroTypes.h"
#include "AeroDockingStation.generated.h"

class UStaticMeshComponent;
class AAeroDronePawn;

/**
 * Home base for one airframe: a pad the drone takes off from and lands back on.
 *
 * Owns the spawn and the mission hand-off so a level only has to contain a station, not a drone.
 * The pad is deliberately collision-free: in a training environment nothing should be able to bump
 * the airframe off its dock between runs.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroDockingStation : public AActor
{
	GENERATED_BODY()

public:
	AAeroDockingStation();

	virtual void BeginPlay() override;
	virtual void OnConstruction(const FTransform& Transform) override;

	/** Spawn the airframe on the pad and register it. Returns the existing drone if already placed. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Dock")
	AAeroDronePawn* SpawnDrone();

	/** The station the level was built around, however many others there are. */
	static AAeroDockingStation* FindPrimary(const UWorld* World);

	/**
	 * Put up to Count more stations into the world, each in a region of its own and with its own drone on the
	 * pad, in place of any earlier ones. The primary station's region is left out. Returns the new stations.
	 */
	static TArray<AAeroDockingStation*> PlaceInRegions(UWorld& World, int32 Count);

	/** Take those stations and their drones away again. */
	static void RemoveFromRegions(UWorld& World);

	/** World transform the drone is spawned at: pad centre, half a pad above the deck. */
	UFUNCTION(BlueprintPure, Category = "Aero|Dock")
	FTransform GetDroneSpawnTransform() const;

	/** Airframe class to deploy. Falls back to AAeroDronePawn when unset. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock")
	TSubclassOf<AAeroDronePawn> DroneClass;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Dock")
	TObjectPtr<UStaticMeshComponent> Pad;

	/** Half-extents of the pad deck, cm. Drives the visual scale. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock")
	FVector PadExtent = FVector(300.0f, 300.0f, 20.0f);

	/** Deploy an airframe as soon as the level starts. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock")
	bool bSpawnDroneOnBeginPlay = true;

	/** Hand the spawned drone to the local player so PIE looks through its gimbal. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock")
	bool bPossessSpawnedDrone = true;

	/** Start the mission (spin-up, climb, patrol) immediately after spawning. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock")
	bool bLaunchMissionOnBeginPlay = true;

	/**
	 * Further stations that the primary one places when the level is played, each in another region with a drone
	 * that patrols there. A trainer asks for the number it needs instead.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Dock", meta = (ClampMin = "0", ClampMax = "4"))
	int32 StationsInOtherRegions = 4;

	/** 0 for the primary station; the others and their drones are numbered from 1. */
	int32 FleetIndex = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Dock")
	TObjectPtr<AAeroDronePawn> DockedDrone;

protected:
	/** Place the other regions' stations and launch their drones. */
	void OpenOtherRegions();

	/** Pad centres found so far for the other regions. */
	TMap<EAeroZoneId, FVector> RegionSites;

	/** Keep the pad mesh scaled to PadExtent when the value is edited in the level. */
	void ApplyPadScale();

	/**
	 * Put the authored helipad mesh on the Pad component, overriding any mesh a level instance
	 * happened to save. Runs outside the constructor so the asset can be loaded normally.
	 */
	void ApplyAuthoredPadMesh();

	/**
	 * True when Pad carries the authored helipad mesh instead of the unit-cube fallback. The authored
	 * mesh is modelled at final size with the deck top at +PadExtent.Z, so scaling it would shrink it.
	 */
	bool bPadUsesImportedMesh = false;
};
