// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroGroundTruthRecorder.h"
#include "Sensors/AeroRecordWriter.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Core/AeroTypes.h"
#include "Core/AeroDatasetManifest.h"
#include "Disaster/AeroDisasterSubsystem.h"

namespace
{
	FString ResolveTimelinePath(const UWorld* World)
	{
		const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();
		const FString Root = Settings ? Settings->GetAbsoluteDatasetRoot() : FPaths::ProjectDir();
		const FString DroneId = Settings ? Settings->DroneId : TEXT("DRN-001");
		const UAeroDisasterSubsystem* Disasters = World
			? World->GetSubsystem<UAeroDisasterSubsystem>()
			: nullptr;
		const FString RunId = Disasters && !Disasters->GetScenarioRunId().IsEmpty()
			? Disasters->GetScenarioRunId()
			: TEXT("unscoped");

		return FPaths::Combine(
			FPaths::Combine(FPaths::Combine(Root, TEXT("GroundTruth"), DroneId), RunId),
			TEXT("disaster_timeline.jsonl"));
	}
}

AAeroGroundTruthRecorder::AAeroGroundTruthRecorder()
{
	PrimaryActorTick.bCanEverTick = false;
	SetActorEnableCollision(false);
}

void AAeroGroundTruthRecorder::BeginPlay()
{
	Super::BeginPlay();

	TimelinePath = ResolveTimelinePath(GetWorld());

	// Each play session has its own timeline so seeds and labels from earlier training runs are preserved.
	IFileManager::Get().Delete(*TimelinePath, false, true, true);
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(TimelinePath), true);

	if (UWorld* World = GetWorld())
	{
		if (UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			Clock->OnTimeAdvanced.AddDynamic(this, &AAeroGroundTruthRecorder::HandleSimTimeAdvanced);
		}
		else
		{
			UE_LOG(LogAeroSentinel, Warning,
				TEXT("Ground truth recorder %s found no simulation clock; the timeline will stay empty"), *GetName());
		}
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Ground truth recorder writing to %s"), *TimelinePath);

	// Emit the initial state straight away so the file never starts with a missing first sample.
	WriteTimelineSample();
}

void AAeroGroundTruthRecorder::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (UWorld* World = GetWorld())
	{
		if (UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			Clock->OnTimeAdvanced.RemoveDynamic(this, &AAeroGroundTruthRecorder::HandleSimTimeAdvanced);
		}
	}

	Super::EndPlay(EndPlayReason);
}

void AAeroGroundTruthRecorder::HandleSimTimeAdvanced(double SimulationSeconds, float DeltaSimSeconds)
{
	const double Interval = FMath::Max(SampleIntervalSimSeconds, 0.05f);
	PendingSimSeconds += DeltaSimSeconds;

	if (PendingSimSeconds >= Interval)
	{
		PendingSimSeconds = FMath::Fmod(PendingSimSeconds, Interval);

		// The line describes the instant its own interval ended, which is now minus what is still
		// pending - not the end of a step that may have crossed several intervals at once.
		WriteTimelineSampleAt(SimulationSeconds - PendingSimSeconds);
	}
}

void AAeroGroundTruthRecorder::WriteTimelineSample()
{
	const UWorld* World = GetWorld();
	const UAeroSimClockSubsystem* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr;
	WriteTimelineSampleAt(Clock ? Clock->GetSimulationSeconds() : 0.0);
}

void AAeroGroundTruthRecorder::WriteTimelineSampleAt(double SampleSimSeconds)
{
	const UWorld* World = GetWorld();
	if (!World || !AeroRecord::IsRecording())
	{
		return;
	}

	TimelinePath = ResolveTimelinePath(World);

	UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>();
	if (!Disasters)
	{
		return;
	}

	// The state written has to be the state AT this instant. Reading whatever the last hazard tick left
	// behind is what made a timeline recorded from a batch step that renders no frames disagree with
	// the records taken at the same simulated time.
	Disasters->SyncToSimTime(SampleSimSeconds);

	TArray<FAeroDisasterInstance> Instances;
	Disasters->GetInstances(Instances);

	if (Instances.Num() == 0)
	{
		// No scenario running: nothing to label, and an empty block would just pad the file.
		return;
	}

	const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	const double Now = SampleSimSeconds;
	const FString UtcIso = Clock ? Clock->GetIso8601AtSimSeconds(SampleSimSeconds) : FString();

	FString Block;

	for (const FAeroDisasterInstance& Instance : Instances)
	{
		TSharedRef<FJsonObject> Line = MakeShared<FJsonObject>();
		Line->SetStringField(TEXT("schema"), TEXT("aero.disaster_timeline/1"));
		Line->SetStringField(TEXT("scenario_engine_version"), AeroDataset::GetScenarioEngineVersion());
		Line->SetNumberField(TEXT("sim_seconds"), Now);
		Line->SetStringField(TEXT("utc_iso"), UtcIso);
		Line->SetStringField(TEXT("scenario_run_id"), Disasters ? Disasters->GetScenarioRunId() : TEXT("unscoped"));
		// The seed lets a run that contains several episodes be split back into them: instance ids are
		// unique per spawn, but the seed is what says which scenario an instance belonged to.
		Line->SetNumberField(TEXT("scenario_seed"), Disasters->GetScenarioSeed());
		Line->SetNumberField(TEXT("scenario_episode"), Disasters->GetScenarioEpisodeIndex());
		Line->SetStringField(TEXT("instance_id"), Instance.InstanceId);
		Line->SetStringField(TEXT("disaster_type"), AeroDisasterNames::TypeToName(Instance.DisasterType));
		Line->SetStringField(TEXT("disaster_phase"), AeroDisasterNames::PhaseToName(Instance.Phase));
		Line->SetNumberField(TEXT("severity"), Instance.Severity);
		Line->SetNumberField(TEXT("affected_radius_cm"), Instance.AffectedRadiusCm);
		Line->SetNumberField(TEXT("water_depth_cm"), Instance.WaterDepthCm);
		Line->SetNumberField(TEXT("fire_intensity"), Instance.FireIntensity);
		Line->SetNumberField(TEXT("elapsed_sim_seconds"), Instance.ElapsedSimSeconds);

		TSharedRef<FJsonObject> OriginObject = MakeShared<FJsonObject>();
		OriginObject->SetNumberField(TEXT("x"), Instance.Origin.X);
		OriginObject->SetNumberField(TEXT("y"), Instance.Origin.Y);
		OriginObject->SetNumberField(TEXT("z"), Instance.Origin.Z);
		Line->SetObjectField(TEXT("origin_cm"), OriginObject);

		FString Serialized;
		const TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Serialized);
		FJsonSerializer::Serialize(Line, Writer);
		Writer->Close();

		Block += Serialized;
		Block += LINE_TERMINATOR;
	}

	if (Block.IsEmpty())
	{
		return;
	}

	IFileManager::Get().MakeDirectory(*FPaths::GetPath(TimelinePath), true);

	if (!FFileHelper::SaveStringToFile(Block, *TimelinePath,
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM, &IFileManager::Get(), EFileWrite::FILEWRITE_Append))
	{
		UE_LOG(LogAeroSentinel, Error, TEXT("Ground truth recorder failed to append to %s"), *TimelinePath);
		return;
	}

	WrittenLineCount += Instances.Num();

	// Leave the hazards at the present instant so every other reader this frame sees "now".
	if (Clock)
	{
		Disasters->SyncToSimTime(Clock->GetSimulationSeconds());
	}
}
