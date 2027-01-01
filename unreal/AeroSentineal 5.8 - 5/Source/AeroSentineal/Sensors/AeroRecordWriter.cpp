// Copyright AeroSentinel. All Rights Reserved.

#include "Sensors/AeroRecordWriter.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "Async/Async.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Math/RandomStream.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Core/AeroGeoSubsystem.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Core/AeroTypes.h"
#include "Drone/AeroBatteryComponent.h"
#include "Drone/AeroDronePawn.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Sensors/AeroSensorComponent.h"
#include "World/AeroZoneVolume.h"
#include "World/AeroRegionSubsystem.h"
#include "Core/AeroDatasetManifest.h"

namespace
{
	/** Strips the "EnumType::" prefix UEnum::GetValueAsString adds. */
	FString ShortEnumName(const FString& FullName)
	{
		int32 SeparatorIndex = INDEX_NONE;
		if (FullName.FindLastChar(TEXT(':'), SeparatorIndex))
		{
			return FullName.Mid(SeparatorIndex + 1);
		}
		return FullName;
	}

	int32 GetNoiseScenarioSeed(const UAeroSensorComponent* Sensor)
	{
		const UWorld* World = Sensor ? Sensor->GetWorld() : nullptr;
		const UAeroDisasterSubsystem* Disasters = World
			? World->GetSubsystem<UAeroDisasterSubsystem>()
			: nullptr;
		return Disasters ? Disasters->GetScenarioSeed() : 0;
	}

	uint32 MakeNoiseSeed(const UAeroSensorComponent* Sensor, double SimulationSeconds, int32 ChannelSalt)
	{
		const int32 SampleIndex = Sensor ? Sensor->SampleCount : 0;
		const int64 TimeKey = FMath::RoundToInt64(SimulationSeconds * 100.0);
		uint32 Seed = HashCombine(GetTypeHash(GetNoiseScenarioSeed(Sensor)), GetTypeHash(SampleIndex));
		Seed = HashCombine(Seed, GetTypeHash(TimeKey));
		// Drones that fly together take their samples at the same moments, but not with the same errors.
		const AAeroDronePawn* Drone = Sensor ? Cast<AAeroDronePawn>(Sensor->GetOwner()) : nullptr;
		if (Drone && Drone->FleetIndex > 0) Seed = HashCombine(Seed, GetTypeHash(Drone->FleetIndex));
		return HashCombine(Seed, GetTypeHash(ChannelSalt));
	}

	bool SerializeRecord(const TSharedRef<FJsonObject>& Record, FString& OutSerialized)
	{
		const TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&OutSerialized);
		const bool bSerialized = FJsonSerializer::Serialize(Record, Writer);
		Writer->Close();
		return bSerialized;
	}

	FString SaveSerializedRecord(const FString& Serialized, const FString& Directory, const FString& BaseFileName)
	{
		IFileManager::Get().MakeDirectory(*Directory, true);

		const FString RecordPath = FPaths::Combine(Directory, BaseFileName + TEXT(".json"));
		const FString PendingPath = RecordPath + TEXT(".tmp");
		if (!FFileHelper::SaveStringToFile(Serialized, *PendingPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
			|| !IFileManager::Get().Move(*RecordPath, *PendingPath))
		{
			IFileManager::Get().Delete(*PendingPath);
			UE_LOG(LogAeroSentinel, Error, TEXT("Failed to write sensor record %s"), *RecordPath);
			return FString();
		}

		return RecordPath;
	}
}

namespace AeroRecord
{
	bool IsRecording()
	{
		static const bool bRecording = !FParse::Param(FCommandLine::Get(), TEXT("AeroNoRecords"));
		return bRecording;
	}

	bool ResolveRegion(const UWorld* World, const FVector& WorldLocation, FString& OutRegionId, FString& OutRegionName)
	{
		OutRegionId = TEXT("None");
		OutRegionName = TEXT("Outside");

		if (!World)
		{
			return false;
		}

		// Delegated to the region subsystem rather than re-implementing its loop: two copies of the
		// containment and priority rule drifted apart before (they disagreed on the tie-break), and a
		// record that names a different region than the subsystem reports is worse than no region at all.
		const UAeroRegionSubsystem* Regions = World->GetSubsystem<UAeroRegionSubsystem>();
		if (!Regions)
		{
			return false;
		}

		EAeroZoneId Zone = EAeroZoneId::None;
		if (!Regions->TryGetZoneAtLocation(WorldLocation, Zone))
		{
			return false;
		}

		OutRegionId = UAeroRegionSubsystem::ZoneIdToName(Zone);
		if (const AAeroZoneVolume* Volume = Regions->GetZoneVolume(Zone))
		{
			OutRegionName = Volume->ZoneDisplayName.IsEmpty() ? OutRegionId : Volume->ZoneDisplayName;
		}
		else
		{
			OutRegionName = OutRegionId;
		}

		return true;
	}

	FString BuildSensorDirectory(const UAeroSensorComponent* Sensor)
	{
		const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();
		const FString SensorName = Sensor ? Sensor->SensorName : TEXT("Sensor");
		const AAeroDronePawn* Drone = Sensor ? Cast<AAeroDronePawn>(Sensor->GetOwner()) : nullptr;
		const FString DroneId = Drone ? Drone->GetDroneId() : Settings->DroneId;
		const FString Root = Settings ? Settings->GetAbsoluteDatasetRoot() : FPaths::ProjectDir();
		const UWorld* World = Sensor ? Sensor->GetWorld() : nullptr;
		const UAeroDisasterSubsystem* Disasters = World
			? World->GetSubsystem<UAeroDisasterSubsystem>()
			: nullptr;
		const FString RunId = Disasters && !Disasters->GetScenarioRunId().IsEmpty()
			? Disasters->GetScenarioRunId()
			: TEXT("unscoped");

		return FPaths::Combine(FPaths::Combine(Root, SensorName, DroneId), RunId);
	}

	FString BuildBaseFileName(const UAeroSensorComponent* Sensor)
	{
		if (!Sensor)
		{
			return TEXT("sensor_unknown");
		}

		FString TimestampToken;
		if (const UWorld* World = Sensor->GetWorld())
		{
			if (const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
			{
				// The sample's OWN instant, not the clock's current one: a step that crossed several capture
				// intervals would otherwise name every one of those samples after the same second.
				// ISO-8601 carries ':' characters, which Windows rejects in a filename.
				const FDateTime Utc = Clock->GetUtcAtSimSeconds(Sensor->GetActiveSampleSimSeconds());
				TimestampToken = FString::Printf(TEXT("%04d%02d%02dT%02d%02d%02d"),
					Utc.GetYear(), Utc.GetMonth(), Utc.GetDay(),
					Utc.GetHour(), Utc.GetMinute(), Utc.GetSecond());
			}
		}

		return FString::Printf(TEXT("%s_%s_%06d"), *Sensor->SensorName.ToLower(), *TimestampToken, Sensor->SampleCount);
	}

	TSharedRef<FJsonObject> BuildCrsBlock(const UWorld* World)
	{
		const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();

		FGeographicCoordinates Origin;
		Origin.Latitude = Settings ? Settings->OriginLatitude : 0.0;
		Origin.Longitude = Settings ? Settings->OriginLongitude : 0.0;
		Origin.Altitude = Settings ? Settings->OriginAltitude : 0.0;

		// Ask the world where its own origin sits rather than trusting the configuration: what a
		// consumer needs is the transform that produced these numbers, not the one that was intended.
		bool bFromGeoSystem = false;
		if (World)
		{
			if (const UAeroGeoSubsystem* Geo = World->GetSubsystem<UAeroGeoSubsystem>())
			{
				FGeographicCoordinates EngineOrigin;
				if (Geo->EngineToGeographic(FVector::ZeroVector, EngineOrigin))
				{
					Origin = EngineOrigin;
					bFromGeoSystem = true;
				}
			}
		}

		TSharedRef<FJsonObject> Crs = MakeShared<FJsonObject>();
		Crs->SetStringField(TEXT("horizontal_crs"), TEXT("EPSG:4326"));
		Crs->SetStringField(TEXT("vertical_datum"), TEXT("wgs84_ellipsoid"));
		Crs->SetStringField(TEXT("altitude_units"), TEXT("metres"));
		Crs->SetStringField(TEXT("engine_axes"), TEXT("+X forward, +Y right, +Z up, centimetres"));
		Crs->SetNumberField(TEXT("engine_origin_latitude"), Origin.Latitude);
		Crs->SetNumberField(TEXT("engine_origin_longitude"), Origin.Longitude);
		Crs->SetNumberField(TEXT("engine_origin_altitude_m"), Origin.Altitude);
		Crs->SetStringField(TEXT("origin_source"),
			bFromGeoSystem ? TEXT("georeferencing_system") : TEXT("settings_fallback"));
		return Crs;
	}

	TSharedRef<FJsonObject> BuildBaseRecord(const UAeroSensorComponent* Sensor, double SimulationSeconds)
	{
		const UWorld* World = Sensor ? Sensor->GetWorld() : nullptr;
		const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();
		const AAeroDronePawn* Drone = Sensor ? Cast<AAeroDronePawn>(Sensor->GetOwner()) : nullptr;

		TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
		Root->SetStringField(TEXT("schema"), TEXT("aero.sensor_record/1"));
		Root->SetStringField(TEXT("scenario_engine_version"), AeroDataset::GetScenarioEngineVersion());
		Root->SetStringField(TEXT("drone_id"), Drone ? Drone->GetDroneId() : Settings->DroneId);
		Root->SetStringField(TEXT("sensor"), Sensor ? Sensor->SensorName : TEXT("Unknown"));
		Root->SetNumberField(TEXT("skipped_captures_total"), Sensor ? Sensor->SkippedCaptureCount : 0);
		Root->SetNumberField(TEXT("sample_index"), Sensor ? Sensor->SampleCount : -1);
		Root->SetNumberField(TEXT("sim_seconds"), SimulationSeconds);
		const UAeroDisasterSubsystem* Disasters = World
			? World->GetSubsystem<UAeroDisasterSubsystem>()
			: nullptr;
		Root->SetStringField(
			TEXT("scenario_run_id"),
			Disasters && !Disasters->GetScenarioRunId().IsEmpty()
				? Disasters->GetScenarioRunId()
				: TEXT("unscoped"));
		if (Disasters)
		{
			Root->SetNumberField(TEXT("scenario_seed"), Disasters->GetScenarioSeed());
			Root->SetNumberField(TEXT("scenario_episode"), Disasters->GetScenarioEpisodeIndex());
			Root->SetNumberField(TEXT("scenario_elapsed_s"), SimulationSeconds - Disasters->GetScenarioStartSimSeconds());
		}

		FString UtcIso;
		if (World)
		{
			if (const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
			{
				UtcIso = Clock->GetSimulationUtcIso8601();
			}
		}
		Root->SetStringField(TEXT("utc_iso"), UtcIso);
		Root->SetStringField(TEXT("label_taxonomy_version"), AeroDataset::GetLabelTaxonomyVersion());

		// Every record carries the frame it was measured in, so a sample can never again be read in the
		// wrong place just because the level origin changed between runs.
		Root->SetObjectField(TEXT("crs"), BuildCrsBlock(World));

		// Pose in both frames from the one code path that owns the WGS84 contract.
		const FVector Location = Sensor ? Sensor->GetComponentLocation() : FVector::ZeroVector;
		const FRotator Rotation = Sensor ? Sensor->GetComponentRotation() : FRotator::ZeroRotator;

		FAeroGeoPose Pose;
		if (World)
		{
			if (const UAeroGeoSubsystem* Geo = World->GetSubsystem<UAeroGeoSubsystem>())
			{
				Geo->GetGeoPose(Location, Rotation, Pose);
			}
		}

		TSharedRef<FJsonObject> LocationObject = MakeShared<FJsonObject>();
		LocationObject->SetNumberField(TEXT("x"), Pose.EngineLocation.X);
		LocationObject->SetNumberField(TEXT("y"), Pose.EngineLocation.Y);
		LocationObject->SetNumberField(TEXT("z"), Pose.EngineLocation.Z);

		TSharedRef<FJsonObject> RotationObject = MakeShared<FJsonObject>();
		RotationObject->SetNumberField(TEXT("pitch"), Pose.EngineRotation.Pitch);
		RotationObject->SetNumberField(TEXT("yaw"), Pose.EngineRotation.Yaw);
		RotationObject->SetNumberField(TEXT("roll"), Pose.EngineRotation.Roll);

		TSharedRef<FJsonObject> Wgs84 = MakeShared<FJsonObject>();
		Wgs84->SetNumberField(TEXT("latitude"), Pose.Latitude);
		Wgs84->SetNumberField(TEXT("longitude"), Pose.Longitude);
		Wgs84->SetNumberField(TEXT("altitude_m"), Pose.AltitudeMeters);

		TSharedRef<FJsonObject> PoseObject = MakeShared<FJsonObject>();
		PoseObject->SetObjectField(TEXT("engine_location_cm"), LocationObject);
		PoseObject->SetObjectField(TEXT("engine_rotation_deg"), RotationObject);
		PoseObject->SetObjectField(TEXT("wgs84"), Wgs84);
		Root->SetObjectField(TEXT("pose"), PoseObject);

		// Region attribution: every record is locatable by named area, not just by coordinates.
		FString RegionId;
		FString RegionName;
		const bool bInZone = ResolveRegion(World, Location, RegionId, RegionName);
		TSharedRef<FJsonObject> Region = MakeShared<FJsonObject>();
		Region->SetStringField(TEXT("region_id"), RegionId);
		Region->SetStringField(TEXT("region_name"), RegionName);
		Region->SetBoolField(TEXT("inside_zone_volume"), bInZone);

		// The zone boxes are semantic regions, not a tiling, so a sample taken in the gap between two of
		// them is inside no zone. That is a true statement about the level and is kept in
		// inside_zone_volume, but it left a large share of records with region_id "None" and no area a
		// consumer could stratify by. The nearest zone is therefore written alongside, with the distance
		// that justifies it, so a consumer can either use it or reject it on distance.
		Region->SetStringField(TEXT("region_source"), bInZone ? TEXT("inside_zone_volume") : TEXT("none"));
		if (const UAeroRegionSubsystem* Regions = World ? World->GetSubsystem<UAeroRegionSubsystem>() : nullptr)
		{
			EAeroZoneId Nearest = EAeroZoneId::None;
			float NearestDistanceCm = 0.0f;
			if (Regions->ResolveNearestZone(Location, Nearest, NearestDistanceCm))
			{
				Region->SetStringField(TEXT("nearest_region_id"), UAeroRegionSubsystem::ZoneIdToName(Nearest));
				Region->SetNumberField(TEXT("nearest_region_distance_cm"), NearestDistanceCm);
			}
		}

		Root->SetObjectField(TEXT("region"), Region);

		// Vehicle context, present only for sensors mounted on the airframe.
		if (Drone)
		{
			TSharedRef<FJsonObject> Vehicle = MakeShared<FJsonObject>();
			Vehicle->SetStringField(TEXT("state"), ShortEnumName(UEnum::GetValueAsString(Drone->GetDroneState())));

			if (const UAeroBatteryComponent* Battery = Drone->GetBattery())
			{
				Vehicle->SetNumberField(TEXT("battery_fraction"), Battery->GetStateOfChargeFraction());
				Vehicle->SetNumberField(TEXT("battery_wh"), Battery->RemainingWh);
			}

			Root->SetObjectField(TEXT("vehicle"), Vehicle);
		}

		// Ground truth comes from the live disaster instances, so a record can only ever carry truth a
		// running scenario actually generated. Outside every footprint that truth is None / Idle, and
		// saying so is the correct label rather than a placeholder.
		TSharedRef<FJsonObject> GroundTruth = MakeShared<FJsonObject>();

		FAeroGroundTruth DisasterTruth;
		bool bHazardFound = false;

		// Complete label set. A sample point can sit inside a flood footprint and a fire's smoke at the
		// same instant, and the dominant-only query returns whichever family is momentarily less severe,
		// so the other one was never written and a detector learned a real hazard as background.
		TArray<FAeroGroundTruth> AllTruths;

		if (Disasters)
		{
			bHazardFound = Disasters->GetGroundTruthAtLocation(Location, DisasterTruth);
			Disasters->GetGroundTruthsAtLocation(Location, AllTruths);
		}

		if (bHazardFound)
		{
			GroundTruth->SetStringField(TEXT("disaster_type"), AeroDisasterNames::TypeToName(DisasterTruth.DisasterType));
			GroundTruth->SetStringField(TEXT("disaster_phase"), AeroDisasterNames::PhaseToName(DisasterTruth.DisasterPhase));
			GroundTruth->SetStringField(TEXT("instance_id"), DisasterTruth.InstanceId);
			GroundTruth->SetNumberField(TEXT("severity"), DisasterTruth.Severity);
			GroundTruth->SetNumberField(TEXT("affected_radius_cm"), DisasterTruth.AffectedRadiusCm);
			GroundTruth->SetNumberField(TEXT("distance_to_origin_cm"), DisasterTruth.DistanceToOriginCm);
			GroundTruth->SetNumberField(TEXT("water_depth_cm"), DisasterTruth.WaterDepthCm);
			GroundTruth->SetNumberField(TEXT("fire_intensity"), DisasterTruth.FireIntensity);
			GroundTruth->SetNumberField(TEXT("seismic_intensity"), DisasterTruth.SeismicIntensity);
		}
		else
		{
			GroundTruth->SetStringField(TEXT("disaster_type"), TEXT("None"));
			GroundTruth->SetStringField(TEXT("disaster_phase"), TEXT("Idle"));
		}

		TArray<TSharedPtr<FJsonValue>> TruthEntries;
		TruthEntries.Reserve(AllTruths.Num());
		for (const FAeroGroundTruth& Truth : AllTruths)
		{
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("disaster_type"), AeroDisasterNames::TypeToName(Truth.DisasterType));
			Entry->SetNumberField(TEXT("label_class_index"), AeroDataset::GetLabelClassIndex(Truth.DisasterType));
			Entry->SetStringField(TEXT("disaster_phase"), AeroDisasterNames::PhaseToName(Truth.DisasterPhase));
			Entry->SetStringField(TEXT("instance_id"), Truth.InstanceId);
			Entry->SetNumberField(TEXT("severity"), Truth.Severity);
			Entry->SetNumberField(TEXT("affected_radius_cm"), Truth.AffectedRadiusCm);
			Entry->SetNumberField(TEXT("distance_to_origin_cm"), Truth.DistanceToOriginCm);
			if (Truth.WaterDepthCm > 0.0f)
			{
				Entry->SetNumberField(TEXT("water_depth_cm"), Truth.WaterDepthCm);
			}
			if (Truth.FireIntensity > 0.0f)
			{
				Entry->SetNumberField(TEXT("fire_intensity"), Truth.FireIntensity);
			}
			if (Truth.SeismicIntensity > 0.0f)
			{
				Entry->SetNumberField(TEXT("seismic_intensity"), Truth.SeismicIntensity);
			}
			TruthEntries.Add(MakeShared<FJsonValueObject>(Entry));
		}

		GroundTruth->SetNumberField(TEXT("hazard_count"), TruthEntries.Num());
		GroundTruth->SetArrayField(TEXT("instances"), TruthEntries);

		Root->SetObjectField(TEXT("ground_truth"), GroundTruth);

		return Root;
	}

	FString SaveRecord(const TSharedRef<FJsonObject>& Record, const FString& Directory, const FString& BaseFileName)
	{
		if (!IsRecording()) return FString();
		FString Serialized;
		if (!SerializeRecord(Record, Serialized))
		{
			UE_LOG(LogAeroSentinel, Error, TEXT("Failed to serialize sensor record %s"), *BaseFileName);
			return FString();
		}
		return SaveSerializedRecord(Serialized, Directory, BaseFileName);
	}

	void SaveRecordAsync(const TSharedRef<FJsonObject>& Record, const FString& Directory, const FString& BaseFileName)
	{
		if (!IsRecording()) return;
		FString Serialized;
		if (!SerializeRecord(Record, Serialized))
		{
			UE_LOG(LogAeroSentinel, Error, TEXT("Failed to serialize sensor record %s"), *BaseFileName);
			return;
		}

		Async(EAsyncExecution::ThreadPool,
			[Serialized = MoveTemp(Serialized), Directory, BaseFileName]()
			{
				SaveSerializedRecord(Serialized, Directory, BaseFileName);
			});
	}

	float GaussianSample(const UAeroSensorComponent* Sensor, double SimulationSeconds, int32 ChannelSalt)
	{
		// Box-Muller: two uniforms in, one standard normal out.
		FRandomStream Stream(static_cast<int32>(MakeNoiseSeed(Sensor, SimulationSeconds, ChannelSalt)));
		const float Uniform1 = FMath::Max(Stream.GetFraction(), 1.0e-6f);
		const float Uniform2 = Stream.GetFraction();
		return FMath::Sqrt(-2.0f * FMath::Loge(Uniform1)) * FMath::Cos(2.0f * PI * Uniform2);
	}

	float DeterministicFraction(const UAeroSensorComponent* Sensor, double SimulationSeconds, int32 ChannelSalt)
	{
		FRandomStream Stream(static_cast<int32>(MakeNoiseSeed(Sensor, SimulationSeconds, ChannelSalt)));
		return Stream.GetFraction();
	}
}
