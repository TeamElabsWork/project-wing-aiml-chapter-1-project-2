// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "UObject/SoftObjectPtr.h"
#include "AeroSimSettings.generated.h"

class AAeroDisasterActor;

/**
 * Project-wide configuration for the AeroSentinel simulation.
 *
 * Found in the editor under Project Settings -> Game -> AeroSentinel Simulation, and persisted
 * to Config/DefaultGame.ini. This is the single source of truth shared by the Unreal side and
 * the external B1/B2 Python modules (which read the same values from Simulation/Config).
 */
UCLASS(config = Game, defaultconfig, meta = (DisplayName = "AeroSentinel Simulation"))
class AEROSENTINEAL_API UAeroSimSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UAeroSimSettings();

	// ---------------------------------------------------------------- Data

	/** Dataset root, relative to the project directory. Receives every exported record. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Data")
	FString DatasetRootDirectory = TEXT("Simulation/Datasets");

	/** Identifier stamped into every record produced by this simulation instance. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Data")
	FString DroneId = TEXT("DRN-001");

	UPROPERTY(config, EditAnywhere, Category = "Scenario")
	TSoftClassPtr<AAeroDisasterActor> FloodActorClass;

	UPROPERTY(config, EditAnywhere, Category = "Scenario")
	TSoftClassPtr<AAeroDisasterActor> FireActorClass;

	UPROPERTY(config, EditAnywhere, Category = "Scenario")
	TSoftClassPtr<AAeroDisasterActor> EarthquakeActorClass;

	// ---------------------------------------------------------------- Time

	/** Simulation seconds advanced per real second at start-up (e.g. 60 = one minute per second). */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Time", meta = (ClampMin = "0.01", ClampMax = "3600.0"))
	float DefaultTimeMultiplier = 1.0f;

	/** UTC instant the simulation clock starts from. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Time", meta = (ClampMin = "1970", ClampMax = "2200"))
	int32 StartYear = 2026;

	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Time", meta = (ClampMin = "1", ClampMax = "12"))
	int32 StartMonth = 6;

	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Time", meta = (ClampMin = "1", ClampMax = "31"))
	int32 StartDay = 1;

	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Time", meta = (ClampMin = "0", ClampMax = "23"))
	int32 StartHourUtc = 6;

	// ---------------------------------------------------------------- Geo

	/** Run the hillside soil-water model in L_Gangtok. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Geo")
	bool bDarjeelingHighlands = true;

	/** Apply the configured WGS84 origin to the world's GeoReferencingSystem at game start. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Geo")
	bool bUseConfiguredGeographicOrigin = true;

	/** WGS84 latitude of the Unreal world origin. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Geo")
	double OriginLatitude = 0.0;

	/** WGS84 longitude of the Unreal world origin. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Geo")
	double OriginLongitude = 0.0;

	/** Altitude (metres above ellipsoid) of the Unreal world origin. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Geo")
	double OriginAltitude = 0.0;

	/** Each hazard starts 15 s into a scenario plus a seeded random share of this. Recording for the
	 *  risk models uses a longer spread, so that there is time to watch a place before its hazard. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Scenario", meta = (ClampMin = "0.0", Units = "s"))
	float HazardStartSpreadSimSeconds = 150.0f;

	/** Let weather develop by itself and hazards follow from it. Off: a fixed set of hazards in fixed weather. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Scenario")
	bool bLivingWorld = true;

	/** Simulated seconds that six hours of weather are compressed into. A new stretch follows after that. */
	UPROPERTY(config, EditAnywhere, BlueprintReadOnly, Category = "Scenario", meta = (ClampMin = "60.0", Units = "s"))
	float LivingWorldHorizonSimSeconds = 900.0f;

	// ---------------------------------------------------------------- Helpers

	/** Absolute on-disk dataset root: project directory + DatasetRootDirectory. */
	UFUNCTION(BlueprintPure, Category = "AeroSentinel|Data")
	FString GetAbsoluteDatasetRoot() const;

	/** UTC instant the simulation clock starts from, built from the Start* fields. */
	UFUNCTION(BlueprintPure, Category = "AeroSentinel|Time")
	FDateTime GetStartUtc() const;
};
