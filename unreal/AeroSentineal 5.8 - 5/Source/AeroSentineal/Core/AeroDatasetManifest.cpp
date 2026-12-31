// Copyright AeroSentinel. All Rights Reserved.

#include "Core/AeroDatasetManifest.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Drone/AeroDronePawn.h"
#include "Sensors/AeroRecordWriter.h"
#include "Sensors/AeroSensorComponent.h"

namespace
{
	/** Index order is the YOLO class order; never reorder without bumping the taxonomy version. */
	const TCHAR* const GLabelClassNames[] =
	{
		TEXT("Flood"),
		TEXT("ForestFire"),
		TEXT("Landslide"),
		TEXT("StructuralDamage"),
		TEXT("Earthquake"),
		TEXT("StormDamage"),
		TEXT("Avalanche")
	};

	const int32 GLabelClassCount = UE_ARRAY_COUNT(GLabelClassNames);

	TSharedRef<FJsonObject> BuildTaxonomy()
	{
		TSharedRef<FJsonObject> Taxonomy = MakeShared<FJsonObject>();
		Taxonomy->SetStringField(TEXT("version"), AeroDataset::GetLabelTaxonomyVersion());

		TArray<TSharedPtr<FJsonValue>> Classes;
		for (int32 Index = 0; Index < GLabelClassCount; ++Index)
		{
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetNumberField(TEXT("index"), Index);
			Entry->SetStringField(TEXT("name"), GLabelClassNames[Index]);
			Classes.Add(MakeShared<FJsonValueObject>(Entry));
		}
		Taxonomy->SetArrayField(TEXT("classes"), Classes);

		// The distinction D1 needs to keep straight: a sample with no hazard is a verified negative,
		// not a sample whose label is missing.
		Taxonomy->SetStringField(TEXT("no_label_meaning"), TEXT("a record with an empty annotations array was taken and contained no hazard (verified negative); a record with annotation_status frame_missing or export_failed has no usable image at all"));
		return Taxonomy;
	}

	/** Declares only the paths the writers create. */
	TSharedRef<FJsonObject> BuildLayout(const FString& Root, const FString& RunId)
	{
		TSharedRef<FJsonObject> Layout = MakeShared<FJsonObject>();
		Layout->SetStringField(TEXT("dataset_root"), Root);
		Layout->SetStringField(TEXT("run_directory"), RunId);
		Layout->SetStringField(TEXT("records"), FString::Printf(
			TEXT("<DatasetRoot>/<SensorName>/<DroneId>/%s/<sensor>_<simutc>_<index>.json"), *RunId));
		Layout->SetStringField(TEXT("frames"), FString::Printf(
			TEXT("<DatasetRoot>/<SensorName>/<DroneId>/%s/<sensor>_<simutc>_<index>.png"), *RunId));
		Layout->SetStringField(TEXT("labels"), FString::Printf(
			TEXT("<DatasetRoot>/<SensorName>/<DroneId>/%s/<sensor>_<simutc>_<index>.txt - YOLO rows 'class xc yc w h' normalised to the frame; same basename as the frame; an empty file is a verified negative"), *RunId));
		Layout->SetStringField(TEXT("segmentation_masks"), FString::Printf(
			TEXT("<DatasetRoot>/<SensorName>/<DroneId>/%s/<sensor>_<simutc>_<index>_mask.png - 8-bit label image, 0 background, pixel value = class index + 1"), *RunId));
		Layout->SetStringField(TEXT("radiometric_frames"), FString::Printf(
			TEXT("<DatasetRoot>/<SensorName>/<DroneId>/%s/<sensor>_<simutc>_<index>_radiometric.png - uint16, temperature_c = raw / 100 - 40"), *RunId));
		Layout->SetStringField(TEXT("ground_truth_timeline"), FString::Printf(
			TEXT("<DatasetRoot>/GroundTruth/<DroneId>/%s/disaster_timeline.jsonl"), *RunId));
		Layout->SetStringField(TEXT("manifest"), FString::Printf(TEXT("<DatasetRoot>/%s/manifest.json"), *RunId));
		return Layout;
	}

	/** Cadence of every sensor on the airframe, so a consumer can tell a gap from a cadence change. */
	TSharedRef<FJsonObject> BuildSensorSchedule(const UWorld* World)
	{
		TSharedRef<FJsonObject> Schedule = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Sensors;

		for (TActorIterator<AAeroDronePawn> It(const_cast<UWorld*>(World)); It; ++It)
		{
			TArray<UAeroSensorComponent*> Found;
			It->GetComponents<UAeroSensorComponent>(Found);
			for (const UAeroSensorComponent* Sensor : Found)
			{
				if (!Sensor)
				{
					continue;
				}

				TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
				Entry->SetStringField(TEXT("sensor"), Sensor->SensorName);
				Entry->SetNumberField(TEXT("interval_sim_seconds"), Sensor->CaptureIntervalSimSeconds);
				Entry->SetBoolField(TEXT("enabled"), Sensor->IsSensorEnabled());
				Sensors.Add(MakeShared<FJsonValueObject>(Entry));
			}

			// This simulator flies one airframe; a second one would need its own manifest.
			break;
		}

		Schedule->SetArrayField(TEXT("sensors"), Sensors);
		return Schedule;
	}
}

FString AeroDataset::GetScenarioEngineVersion()
{
	// Bumped when the SEMANTICS of the truth change, not when code changes: a v2 flood depth meant a
	// scripted fraction of the design depth, a v3 one means a waterline minus the ground under the
	// sample. Mixing the two silently would train on two different physics without noticing.
	return TEXT("3");
}

FString AeroDataset::GetLabelTaxonomyVersion()
{
	// Bumped because the class count grew from 4 to 5. Indices 0-3 are unchanged, so a consumer can
	// keep training on the old columns, but a manifest that claims /1 is now wrong about the last one.
	return TEXT("aero.labels/4");
}

int32 AeroDataset::GetLabelClassCount()
{
	return GLabelClassCount;
}

FString AeroDataset::GetLabelClassName(int32 ClassIndex)
{
	return (ClassIndex >= 0 && ClassIndex < GLabelClassCount) ? FString(GLabelClassNames[ClassIndex]) : FString();
}

int32 AeroDataset::GetLabelClassIndex(EAeroDisasterType Type)
{
	switch (Type)
	{
	case EAeroDisasterType::Flood:
		return 0;
	case EAeroDisasterType::ForestFire:
		return 1;
	case EAeroDisasterType::Landslide:
		return 2;
	case EAeroDisasterType::StructuralDamage:
		return 3;
	case EAeroDisasterType::Earthquake:
		return 4;
	case EAeroDisasterType::StormDamage:
		return 5;
	case EAeroDisasterType::Avalanche:
		return 6;
	case EAeroDisasterType::None:
	default:
		return INDEX_NONE;
	}
}

FString AeroDataset::WriteRunManifest(const UWorld* World)
{
	if (!World || !AeroRecord::IsRecording())
	{
		return FString();
	}

	const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>();
	const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();

	const FString RunId = (Disasters && !Disasters->GetScenarioRunId().IsEmpty())
		? Disasters->GetScenarioRunId()
		: TEXT("unscoped");
	const FString Root = Settings ? Settings->GetAbsoluteDatasetRoot() : FPaths::ProjectDir();
	const FString Directory = FPaths::Combine(Root, RunId);

	TSharedRef<FJsonObject> Manifest = MakeShared<FJsonObject>();
	Manifest->SetStringField(TEXT("schema_version"), TEXT("aero.dataset_manifest/1"));
	Manifest->SetStringField(TEXT("scenario_engine_version"), GetScenarioEngineVersion());
	Manifest->SetStringField(TEXT("run_id"), RunId);
	Manifest->SetStringField(TEXT("drone_id"), Settings ? Settings->DroneId : TEXT("DRN-001"));
	Manifest->SetStringField(TEXT("written_utc"), FDateTime::UtcNow().ToIso8601());
	Manifest->SetStringField(TEXT("engine_version"), FEngineVersion::Current().ToString(EVersionComponent::Patch));

	if (Disasters)
	{
		Manifest->SetNumberField(TEXT("scenario_seed"), Disasters->GetScenarioSeed());
		Manifest->SetNumberField(TEXT("scenario_start_sim_seconds"), Disasters->GetScenarioStartSimSeconds());
	}

	if (Clock)
	{
		Manifest->SetStringField(TEXT("scenario_start_utc"), Clock->GetSimulationUtcIso8601());
		Manifest->SetNumberField(TEXT("time_multiplier"), Clock->GetTimeMultiplier());
	}

	// The transform that produced every lat/lon in this run, from the same code path the records use.
	Manifest->SetObjectField(TEXT("crs"), AeroRecord::BuildCrsBlock(World));
	Manifest->SetObjectField(TEXT("label_taxonomy"), BuildTaxonomy());
	Manifest->SetObjectField(TEXT("layout"), BuildLayout(Root, RunId));
	Manifest->SetObjectField(TEXT("sensor_schedule"), BuildSensorSchedule(World));

	FString Serialized;
	const TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer =
		TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&Serialized);
	FJsonSerializer::Serialize(Manifest, Writer);
	Writer->Close();

	IFileManager::Get().MakeDirectory(*Directory, true);

	// Written through a temporary so a consumer never reads a half-serialised manifest.
	const FString ManifestPath = FPaths::Combine(Directory, TEXT("manifest.json"));
	const FString PendingPath = ManifestPath + TEXT(".tmp");
	if (!FFileHelper::SaveStringToFile(Serialized, *PendingPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		|| !IFileManager::Get().Move(*ManifestPath, *PendingPath))
	{
		IFileManager::Get().Delete(*PendingPath);
		UE_LOG(LogAeroSentinel, Error, TEXT("Failed to write dataset manifest %s"), *ManifestPath);
		return FString();
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Dataset manifest written for run %s to %s"), *RunId, *ManifestPath);
	return ManifestPath;
}
