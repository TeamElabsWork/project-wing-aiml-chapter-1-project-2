// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroDisasterSubsystem.h"
#include "World/AeroLivingWorldSubsystem.h"
#include "World/AeroHighlandLandscape.h"

#include "Core/AeroGeoSubsystem.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroDatasetManifest.h"
#include "Disaster/AeroFireActor.h"
#include "Disaster/AeroFloodActor.h"
#include "Disaster/AeroGroundTruthRecorder.h"
#include "Dom/JsonObject.h"
#include "Engine/World.h"

namespace
{
	struct FConfiguredHazard
	{
		TSubclassOf<AAeroDisasterActor> Class;
		FVector Origin;
		double Trigger = 0, Development = 0, Peak = 0, Recession = 0, Radius = 0, Maximum = 0;
	};

	bool ReadRange(const FJsonObject& Object, const TCHAR* Key, double Low, double High, double& Value)
	{
		return Object.TryGetNumberField(Key, Value) && FMath::IsFinite(Value) && Value >= Low && Value <= High;
	}
}

float UAeroDisasterSubsystem::GetFloodDepthAtLocation(const FVector& Location) const
{
	float Depth = 0.0f;
	for (const auto& Instance : Instances)
	{
		if (const auto* Flood = Cast<AAeroFloodActor>(Instance.Get()))
		{
			Depth = FMath::Max(Depth, Flood->GetGroundTruthAtLocation(Location).WaterDepthCm);
		}
	}
	return Depth;
}

bool UAeroDisasterSubsystem::ApplyExperimentScenario(const FJsonObject& Scenario, const FString& RunId, FString& Error)
{
	if (auto* Living = GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>()) Living->Stop();
	UWorld* World = GetWorld();
	const auto* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr;
	const auto* Geo = World ? World->GetSubsystem<UAeroGeoSubsystem>() : nullptr;
	if (!Clock || !Geo || !Geo->IsGeoReferenceReady())
	{
		Error = TEXT("The active level needs a working GeoReferencingSystem and simulation clock");
		return false;
	}
	if (RunId.IsEmpty() || RunId.Len() > 80)
	{
		Error = TEXT("Expected a run ID of 1-80 letters, numbers, underscores or hyphens");
		return false;
	}
	for (const TCHAR Character : RunId)
	{
		if (!FChar::IsAlnum(Character) && Character != TEXT('_') && Character != TEXT('-'))
		{
			Error = TEXT("Run ID contains an invalid character");
			return false;
		}
	}
	FString Version;
	double Seed;
	const TArray<TSharedPtr<FJsonValue>>* Hazards = nullptr;
	if (!Scenario.TryGetStringField(TEXT("schema_version"), Version) || Version != TEXT("aero.scenario/1")
		|| !ReadRange(Scenario, TEXT("seed"), 0, MAX_int32, Seed) || Seed != FMath::FloorToDouble(Seed)
		|| !Scenario.TryGetArrayField(TEXT("hazards"), Hazards) || Hazards->Num() > 12)
	{
		Error = TEXT("Expected aero.scenario/1 with an integer seed and a hazard list");
		return false;
	}
	TArray<FConfiguredHazard> Definitions;
	for (const auto& Entry : *Hazards)
	{
		const TSharedPtr<FJsonObject>* Hazard = nullptr;
		const TSharedPtr<FJsonObject>* Location = nullptr;
		FString Kind;
		FGeographicCoordinates Coordinate;
		FConfiguredHazard Item;
		if (!Entry.IsValid() || !Entry->TryGetObject(Hazard) || !Hazard || !Hazard->IsValid()
			|| !(*Hazard)->TryGetStringField(TEXT("kind"), Kind)
			|| !(*Hazard)->TryGetObjectField(TEXT("location"), Location)
			|| !ReadRange(**Location, TEXT("lat"), -85, 85, Coordinate.Latitude)
			|| !ReadRange(**Location, TEXT("lon"), -180, 180, Coordinate.Longitude)
			|| !ReadRange(**Hazard, TEXT("trigger_s"), 0, 3600, Item.Trigger)
			|| !ReadRange(**Hazard, TEXT("development_s"), 0, 3600, Item.Development)
			|| !ReadRange(**Hazard, TEXT("peak_s"), 0, 3600, Item.Peak)
			|| !ReadRange(**Hazard, TEXT("recession_s"), 0, 3600, Item.Recession)
			|| !ReadRange(**Hazard, TEXT("radius_m"), UE_DOUBLE_SMALL_NUMBER, 5000, Item.Radius))
		{
			Error = TEXT("Invalid hazard geometry or timing");
			return false;
		}
		const bool bFlood = Kind == TEXT("flood");
		if ((!bFlood && Kind != TEXT("fire")) || !ReadRange(**Hazard,
			bFlood ? TEXT("peak_depth_m") : TEXT("peak_intensity"), UE_DOUBLE_SMALL_NUMBER, bFlood ? 20 : 1, Item.Maximum))
		{
			Error = TEXT("Native scenarios support flood depth and fire intensity");
			return false;
		}
		Item.Class = ResolveActorClass(bFlood ? EAeroDisasterType::Flood : EAeroDisasterType::ForestFire);
		if (!Item.Class || !Item.Class->IsChildOf(bFlood ? AAeroFloodActor::StaticClass() : AAeroFireActor::StaticClass()))
		{
			Error = TEXT("Configured hazard actor class must derive from the matching native flood or fire actor");
			return false;
		}
		Coordinate.Altitude = 0.0;
		FVector Converted;
		FHitResult Ground;
		if (!Geo->GeographicToEngine(Coordinate, Converted) ||
			!World->LineTraceSingleByChannel(Ground, Converted + FVector(0, 0, 500000),
				Converted - FVector(0, 0, 500000), ECC_Visibility))
		{
			Error = TEXT("A hazard location has no visible terrain collision in the active level");
			return false;
		}
		Item.Origin = Ground.ImpactPoint;
		Definitions.Add(Item);
	}
	TArray<AAeroDisasterActor*> NewActors;
	for (const FConfiguredHazard& Item : Definitions)
	{
		auto* Actor = World->SpawnActorDeferred<AAeroDisasterActor>(Item.Class,
			FTransform(Item.Origin), nullptr, nullptr, ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
		if (!Actor)
		{
			for (auto* PendingActor : NewActors)
			{
				PendingActor->Destroy();
			}
			Error = TEXT("Failed to spawn a configured hazard");
			return false;
		}
		Actor->TriggerDelaySimSeconds = Item.Trigger;
		Actor->TriggerDurationSimSeconds = 0.0f;
		Actor->DevelopDurationSimSeconds = Item.Development;
		Actor->PeakDurationSimSeconds = Item.Peak;
		Actor->RecedeDurationSimSeconds = Item.Recession;
		Actor->MaxRadiusCm = Item.Radius * 100;
		Actor->InitialRadiusCm = Actor->MaxRadiusCm * 0.25f;
		if (auto* Flood = Cast<AAeroFloodActor>(Actor))
		{
			Actor->PeakSeverity = 1.0f;
			Flood->PeakWaterDepthCm = Item.Maximum * 100;
		}
		else
		{
			Actor->PeakSeverity = Item.Maximum;
		}
		NewActors.Add(Actor);
	}
	DestroyScenarioInstances(false);
	ScenarioRunId = RunId;
	if (auto* Hills = AAeroHighlandLandscape::ForWorld(World)) Hills->ResetSurfaceWater();
	ScenarioSeed = static_cast<int32>(Seed);
	ScenarioStartSimSeconds = Clock->GetSimulationSeconds();
	bScenarioRunning = true;
	// The external owner supplied this run id, so the manifest is written against it before the first
	// capture can land, and a consumer finds the level origin and layout next to the records it describes.
	AeroDataset::WriteRunManifest(World);
	for (auto* Actor : NewActors)
	{
		Actor->FinishSpawning(Actor->GetActorTransform());
		SpawnedInstances.Add(Actor);
	}
	if (bSpawnGroundTruthRecorder && !SpawnedRecorder)
	{
		SpawnedRecorder = World->SpawnActor<AAeroGroundTruthRecorder>();
	}
	return true;
}
