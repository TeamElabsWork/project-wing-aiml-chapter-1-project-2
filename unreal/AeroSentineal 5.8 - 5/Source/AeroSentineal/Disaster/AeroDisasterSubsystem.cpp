// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroDisasterSubsystem.h"

#include "Algo/Find.h"
#include "Components/WorldPartitionStreamingSourceComponent.h"
#include "TimerManager.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Math/RandomStream.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimSettings.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Drone/AeroDockingStation.h"
#include "Drone/AeroDronePawn.h"
#include "Disaster/AeroDisasterActor.h"
#include "Disaster/AeroEarthquakeActor.h"
#include "Disaster/AeroFireActor.h"
#include "Disaster/AeroFloodActor.h"
#include "Disaster/AeroGroundTruthRecorder.h"
#include "Disaster/AeroLandslideActor.h"
#include "Disaster/AeroStructureActor.h"
#include "World/AeroRegionSubsystem.h"
#include "World/AeroZoneVolume.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroPatrolSubsystem.h"
#include "HAL/IConsoleManager.h"
#include "Core/AeroDatasetManifest.h"
#include "Disaster/AeroStormDamageActor.h"
#include "Disaster/AeroAvalancheActor.h"
#include "EngineUtils.h"
#include "World/AeroLivingWorldSubsystem.h"
#include "World/AeroWeatherDirector.h"

namespace
{
	/** Hazard families in the order the seeded scenario places them, with the zone each belongs to. */
	struct FDisasterPlacement
	{
		EAeroDisasterType Type;
		EAeroZoneId Zone;
	};

	const FDisasterPlacement GScenarioLayout[] =
	{
		{ EAeroDisasterType::Flood,            EAeroZoneId::RiverFloodplain },
		{ EAeroDisasterType::ForestFire,       EAeroZoneId::Forest },
		{ EAeroDisasterType::Landslide,        EAeroZoneId::Hilly },
		{ EAeroDisasterType::StructuralDamage, EAeroZoneId::Village },
		{ EAeroDisasterType::Earthquake,       EAeroZoneId::Hilly }
	};

	/** Zone for a hazard called up by hand. */
	EAeroZoneId ZoneFor(EAeroDisasterType Type)
	{
		const auto* Placement = Algo::FindBy(GScenarioLayout, Type, &FDisasterPlacement::Type);
		return Placement ? Placement->Zone : Type == EAeroDisasterType::StormDamage ? EAeroZoneId::Forest : EAeroZoneId::Hilly;
	}

	const TCHAR* AnomalyHelp = TEXT("aero.Anomaly flood|landslide|fire|damage|quake|storm|avalanche [here|zone], or aero.Anomaly status|clear");
	FAutoConsoleCommand AnomalyCommand(TEXT("aero.Anomaly"), AnomalyHelp,
		FConsoleCommandWithWorldArgsAndOutputDeviceDelegate::CreateLambda(
			[](const TArray<FString>& Args, UWorld* World, FOutputDevice& Out)
			{
				if (auto* Disasters = World ? World->GetSubsystem<UAeroDisasterSubsystem>() : nullptr)
					Disasters->RunAnomalyCommand(Args, Out);
				else
					Out.Log(TEXT("Start Play in the simulation viewport first."));
			}));
}

bool UAeroDisasterSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void UAeroDisasterSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	bLivingWorld = GetDefault<UAeroSimSettings>()->bLivingWorld;
	if (auto* Clock = InWorld.GetSubsystem<UAeroSimClockSubsystem>())
	{
		Clock->OnEnvironmentSlice.AddUObject(this, &UAeroDisasterSubsystem::WatchLivingWorld);
	}
	if (bAutoStartScenario)
	{
		StartScenario(DefaultScenarioSeed);
	}
}

void UAeroDisasterSubsystem::Deinitialize()
{
	ReleaseTrainingStream();
	Instances.Reset();
	SpawnedInstances.Reset();
	SpawnedRecorder = nullptr;
	bScenarioRunning = false;

	Super::Deinitialize();
}

void UAeroDisasterSubsystem::RegisterInstance(AAeroDisasterActor* Instance)
{
	if (!IsValid(Instance) || Instances.Contains(Instance))
	{
		return;
	}

	Instances.Add(Instance);
}

void UAeroDisasterSubsystem::UnregisterInstance(AAeroDisasterActor* Instance)
{
	Instances.RemoveAll([Instance](const TObjectPtr<AAeroDisasterActor>& Entry)
	{
		return Entry == nullptr || Entry == Instance;
	});

	SpawnedInstances.RemoveAll([Instance](const TObjectPtr<AAeroDisasterActor>& Entry)
	{
		return Entry == nullptr || Entry == Instance;
	});
}

int32 UAeroDisasterSubsystem::GetInstanceCount() const
{
	int32 Count = 0;
	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		if (IsValid(Entry))
		{
			++Count;
		}
	}
	return Count;
}

void UAeroDisasterSubsystem::GetInstances(TArray<FAeroDisasterInstance>& OutInstances) const
{
	OutInstances.Reset();

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		if (const AAeroDisasterActor* Instance = Entry.Get())
		{
			OutInstances.Add(Instance->MakeInstanceSnapshot());
		}
	}
}

bool UAeroDisasterSubsystem::GetGroundTruthAtLocation(const FVector& WorldLocation, FAeroGroundTruth& OutGroundTruth) const
{
	OutGroundTruth = FAeroGroundTruth();

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		const AAeroDisasterActor* Instance = Entry.Get();
		if (!Instance)
		{
			continue;
		}

		const FAeroGroundTruth Candidate = Instance->GetGroundTruthAtLocation(WorldLocation);
		if (Candidate.DisasterType == EAeroDisasterType::None)
		{
			continue;
		}

		if (OutGroundTruth.DisasterType == EAeroDisasterType::None || Candidate.Severity > OutGroundTruth.Severity)
		{
			OutGroundTruth = Candidate;
		}
	}

	return OutGroundTruth.DisasterType != EAeroDisasterType::None;
}

void UAeroDisasterSubsystem::GetGroundTruthsAtLocation(const FVector& WorldLocation, TArray<FAeroGroundTruth>& OutGroundTruths) const
{
	OutGroundTruths.Reset();

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		const AAeroDisasterActor* Instance = Entry.Get();
		if (!Instance)
		{
			continue;
		}

		const FAeroGroundTruth Candidate = Instance->GetGroundTruthAtLocation(WorldLocation);
		if (Candidate.DisasterType == EAeroDisasterType::None)
		{
			continue;
		}

		OutGroundTruths.Add(Candidate);
	}

	// Highest severity first, so a consumer that reads only the head of the list still gets the same
	// dominant label the single-truth query returns, and iterating the array is already ordered.
	OutGroundTruths.Sort([](const FAeroGroundTruth& A, const FAeroGroundTruth& B)
	{
		return A.Severity > B.Severity;
	});
}

void UAeroDisasterSubsystem::GetEnvironmentalDeltaAt(const FVector& WorldLocation, FAeroEnvironmentalDelta& OutDelta) const
{
	OutDelta = FAeroEnvironmentalDelta();

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		const AAeroDisasterActor* Instance = Entry.Get();
		if (!Instance)
		{
			continue;
		}

		const FAeroEnvironmentalDelta Contribution = Instance->GetEnvironmentalDeltaAt(WorldLocation);
		OutDelta.TemperatureDeltaC += Contribution.TemperatureDeltaC;
		OutDelta.Co2DeltaPpm += Contribution.Co2DeltaPpm;
		OutDelta.Pm25DeltaUgPerM3 += Contribution.Pm25DeltaUgPerM3;
		OutDelta.VisibilityLossFraction += Contribution.VisibilityLossFraction;
	}

	// Several fires cannot make the world darker than opaque.
	OutDelta.VisibilityLossFraction = FMath::Clamp(OutDelta.VisibilityLossFraction, 0.0f, 0.98f);
}

void UAeroDisasterSubsystem::GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation, float& OutDeltaC) const
{
	OutDeltaC = 0.0f;

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		if (const AAeroDisasterActor* Instance = Entry.Get())
		{
			OutDeltaC += Instance->GetSurfaceTemperatureDeltaCAt(WorldLocation);
		}
	}
}

void UAeroDisasterSubsystem::SyncToSimTime(double SimulationSeconds)
{
	// Every instance answers the same question the sensors are about to ask, at the same instant, so
	// the label of a sample cannot depend on which hazard happened to tick first.
	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		if (AAeroDisasterActor* Instance = Entry.Get())
		{
			Instance->EvaluateAt(SimulationSeconds);
		}
	}
}

bool UAeroDisasterSubsystem::FindNearestInstance(const FVector& WorldLocation, FAeroDisasterInstance& OutInstance, float& OutDistanceCm) const
{
	OutInstance = FAeroDisasterInstance();
	OutDistanceCm = 1.0e9f;

	bool bFound = false;

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		const AAeroDisasterActor* Instance = Entry.Get();
		if (!Instance)
		{
			continue;
		}

		if (Instance->Phase == EAeroDisasterPhase::Idle || Instance->Phase == EAeroDisasterPhase::Terminated)
		{
			continue;
		}

		const float DistanceCm = FVector::Dist2D(WorldLocation, Instance->GetFootprintCentre());
		if (DistanceCm < OutDistanceCm)
		{
			OutDistanceCm = DistanceCm;
			OutInstance = Instance->MakeInstanceSnapshot();
			bFound = true;
		}
	}

	return bFound;
}

void UAeroDisasterSubsystem::StartScenario(int32 Seed)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	if (ScenarioRunId.IsEmpty())
	{
		ScenarioRunId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	}

	if (bScenarioRunning)
	{
		DestroyScenarioInstances(false);
	}

	const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	ScenarioStartSimSeconds = Clock ? Clock->GetSimulationSeconds() : 0.0;
	ScenarioSeed = Seed;

	// Episode, not just seed: a training run that restarts the same scenario produces records that are
	// indistinguishable by seed alone, and an episode boundary is exactly what a consumer must not cross.
	ScenarioEpisodeIndex = NextEpisodeIndex++;
	if (auto* Hills = AAeroHighlandLandscape::ForWorld(World)) Hills->ResetSurfaceWater();
	bScenarioRunning = true;

	// Declare the run before the first record is written: the manifest is what tells a consumer which
	// level origin, seed and layout the records it is about to read were produced under.
	AeroDataset::WriteRunManifest(World);

	FRandomStream Stream(Seed);

	// Anchor on the docking station when the level has one, so the hazards sit in the same frame of
	// reference as the patrol loop rather than at an arbitrary world coordinate.
	FVector Anchor = FVector::ZeroVector;
	const AAeroDockingStation* Station = Cast<AAeroDockingStation>(
		UGameplayStatics::GetActorOfClass(World, AAeroDockingStation::StaticClass()));
	if (Station)
	{
		Anchor = Station->GetActorLocation();
	}

	int32 SpawnedCount = 0;

	auto* Living = World->GetSubsystem<UAeroLivingWorldSubsystem>();
	Causes.Reset();
	if (bLivingWorld && Living)
	{
		Living->Begin(Seed, ScenarioStartSimSeconds);
		SpawnedCount = SpawnPlannedHazards();
		for (TActorIterator<AAeroWeatherDirector> Director(World); Director; ++Director)
		{
			// Before play has begun for the director, it starts following by itself.
			if (Director->HasActorBegunPlay()) Director->FollowLivingWorld();
		}
	}
	else
	{
		if (Living) Living->Stop();
		for (TActorIterator<AAeroWeatherDirector> Director(World); Director; ++Director) Director->StopFollowingLivingWorld();
	}

	if (!bLivingWorld) for (const FDisasterPlacement& Placement : GScenarioLayout)
	{
		const FVector SpawnOrigin = ResolveSpawnOrigin(Placement.Zone, Stream, Anchor);

		// Stagger the triggers so the drone never faces all four at once: an episode has to contain a
		// decision about where to spend its battery, not a single four-way emergency.
		const float TriggerDelay = 15.0f + Stream.FRandRange(0.0f,
			FMath::Max(GetDefault<UAeroSimSettings>()->HazardStartSpreadSimSeconds, 0.0f));

		if (SpawnOne(Placement.Type, SpawnOrigin, TriggerDelay, Stream))
		{
			++SpawnedCount;
		}
	}

	if (bSpawnGroundTruthRecorder && !SpawnedRecorder)
	{
		FActorSpawnParameters RecorderParams;
		RecorderParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

		SpawnedRecorder = World->SpawnActor<AAeroGroundTruthRecorder>(
			AAeroGroundTruthRecorder::StaticClass(), FTransform::Identity, RecorderParams);
	}

	UE_LOG(LogAeroSentinel, Log,
		TEXT("Disaster scenario started: seed %d, %d instance(s) spawned, start sim %.1f s"),
		Seed, SpawnedCount, ScenarioStartSimSeconds);
}

int32 UAeroDisasterSubsystem::SpawnPlannedHazards()
{
	const auto* Living = GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>();
	const FAeroWorldPlan& Plan = Living->GetPlan();
	const double Offset = Living->GetStartSimSeconds() - ScenarioStartSimSeconds;
	FRandomStream Stream(Plan.Seed);
	int32 Count = 0;
	for (const FAeroPlannedHazard& Hazard : Plan.Hazards)
	{
		if (AAeroDisasterActor* Actor = SpawnOne(Hazard.Type, Hazard.Origin, static_cast<float>(Offset + Hazard.Time), Stream))
		{
			Actor->PeakSeverity = Hazard.Severity;
			Causes.Add(Actor->InstanceId, Hazard.Cause);
			UE_LOG(LogAeroSentinel, Log, TEXT("Living world: %s at +%.0f s, %s"),
				*AeroDisasterNames::TypeToName(Hazard.Type), Offset + Hazard.Time, *Hazard.Cause);
			++Count;
		}
	}
	return Count;
}

AAeroDisasterActor* UAeroDisasterSubsystem::ShowHazard(EAeroDisasterType Type, const FVector& Where, float SecondsSinceStart)
{
	const auto* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>();
	FRandomStream Stream(1);
	const double Elapsed = Clock ? Clock->GetSimulationSeconds() - ScenarioStartSimSeconds : 0.0;
	AAeroDisasterActor* Actor = SpawnOne(Type, Where, static_cast<float>(Elapsed - SecondsSinceStart), Stream);
	if (Actor) Actor->PeakSeverity = 1.0f;
	return Actor;
}

void UAeroDisasterSubsystem::WatchLivingWorld(float DeltaSeconds)
{
	auto* Living = bScenarioRunning && bLivingWorld ? GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>() : nullptr;
	if (!Living || !Living->IsRunning() || Living->GetPlanTime() < Living->GetPlan().Horizon) return;
	Living->Continue();
	const TArray<TObjectPtr<AAeroDisasterActor>> Old = SpawnedInstances;
	for (AAeroDisasterActor* Actor : Old)
	{
		if (IsValid(Actor) && Actor->Phase == EAeroDisasterPhase::Terminated) Actor->Destroy();
	}
	SpawnPlannedHazards();
}

void UAeroDisasterSubsystem::StopScenario()
{
	DestroyScenarioInstances(true);
}

void UAeroDisasterSubsystem::ResetScenario(int32 Seed)
{
	DestroyScenarioInstances(false);
	StartScenario(Seed);
}

void UAeroDisasterSubsystem::BeginNewRun()
{
	// The recorder goes too: it keeps the path of the run it was spawned in.
	DestroyScenarioInstances(true);
	ScenarioRunId.Reset();
}

void UAeroDisasterSubsystem::EndExperimentRecording(const FString& ExpectedRun)
{
	if (ExpectedRun.IsEmpty() || ScenarioRunId != ExpectedRun)
	{
		return;
	}

	ScenarioRunId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	AeroDataset::WriteRunManifest(GetWorld());
}

float UAeroDisasterSubsystem::GetSeismicIntensityAtLocation(const FVector& Location) const
{
	float Total = 0.0f;

	for (const TObjectPtr<AAeroDisasterActor>& Entry : Instances)
	{
		const AAeroEarthquakeActor* Quake = Cast<AAeroEarthquakeActor>(Entry.Get());
		if (Quake == nullptr)
		{
			continue;
		}

		Total += Quake->GetSeismicIntensityAtLocation(Location);
	}

	// Two shocks on the same ground shake it harder than one, but a linear sum would let a pair of
	// overlapping epicentres read above the instrument's full scale.
	return FMath::Clamp(Total, 0.0f, 1.0f);
}

void UAeroDisasterSubsystem::RunAnomalyCommand(const TArray<FString>& Args, FOutputDevice& Output)
{
	const FString Cmd = Args.IsEmpty() ? FString() : Args[0].ToLower();
	if (Args.Num() == 1 && Cmd == TEXT("status"))
	{
		Output.Logf(TEXT("Seed %d, run %s, %d hazard(s)"), ScenarioSeed, *ScenarioRunId, GetInstanceCount());
		if (TrainingStream) Output.Logf(TEXT("Loading terrain for %s"), *AeroDisasterNames::TypeToName(PendingType));
		TArray<FAeroDisasterInstance> Report;
		GetInstances(Report);
		for (const auto& Entry : Report)
		{
			Output.Logf(TEXT("%s %s %s severity %.2f at %s"), *Entry.InstanceId,
				*AeroDisasterNames::TypeToName(Entry.DisasterType), *AeroDisasterNames::PhaseToName(Entry.Phase),
				Entry.Severity, *Entry.Origin.ToCompactString());
		}
		return;
	}
	if (Args.Num() == 1 && Cmd == TEXT("clear"))
	{
		ReleaseTrainingStream();
		if (TrainingEvent.IsValid()) TrainingEvent->Destroy();
		TrainingEvent.Reset();
		Output.Log(TEXT("Manual training event cleared."));
		return;
	}
	const TMap<FString, EAeroDisasterType> Types = {
		{TEXT("flood"), EAeroDisasterType::Flood}, {TEXT("landslide"), EAeroDisasterType::Landslide},
		{TEXT("fire"), EAeroDisasterType::ForestFire}, {TEXT("damage"), EAeroDisasterType::StructuralDamage},
		{TEXT("quake"), EAeroDisasterType::Earthquake}, {TEXT("storm"), EAeroDisasterType::StormDamage},
		{TEXT("avalanche"), EAeroDisasterType::Avalanche}};
	const auto* Type = Types.Find(Cmd);
	const FString Site = Args.Num() > 1 ? Args[1].ToLower() : TEXT("here");
	if (!Type || Args.Num() > 2 || (Site != TEXT("here") && Site != TEXT("zone")))
	{
		Output.Log(AnomalyHelp);
		return;
	}
	UWorld* World = GetWorld();
	auto* Drone = Cast<AAeroDronePawn>(UGameplayStatics::GetActorOfClass(World, AAeroDronePawn::StaticClass()));
	const auto* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	if (!bScenarioRunning || !Clock || !Drone)
	{
		Output.Log(TEXT("A running scenario, simulation clock and drone are required."));
		return;
	}

	FVector Location = Drone->GetActorLocation();
	AAeroZoneVolume* Zone = nullptr;
	if (Site == TEXT("zone"))
	{
		const auto* Regions = World->GetSubsystem<UAeroRegionSubsystem>();
		Zone = Regions ? Regions->GetZoneVolume(ZoneFor(*Type)) : nullptr;
		if (!Zone)
		{
			Output.Log(TEXT("That hazard zone is not loaded. Fly closer or use here."));
			return;
		}
		Location = Zone->GetZoneCenter();
	}
	ReleaseTrainingStream();
	FHitResult Ground;
	if (!AAeroHighlandLandscape::TraceTerrain(*World, Location, Ground))
	{
		if (Zone && World->GetWorldPartition())
		{
			// A zone is a cheap persistent landmark. Stream its terrain only when an operator requests it.
			PendingType = *Type;
			PendingSite = Location;
			TerrainDeadline = FPlatformTime::Seconds() + 90;
			TrainingStream = NewObject<UWorldPartitionStreamingSourceComponent>(Zone);
			FStreamingSourceShape& Area = TrainingStream->Shapes.AddDefaulted_GetRef();
			Area.bUseGridLoadingRange = false;
			Area.Radius = 18000;
			TrainingStream->RegisterComponent();
			World->GetTimerManager().SetTimer(TerrainTimer, this, &UAeroDisasterSubsystem::CheckTrainingTerrain, 0.25f, true);
			Output.Logf(TEXT("Loading terrain for %s. The drill starts when the ground is ready."), *Cmd);
		}
		else Output.Log(TEXT("No loaded landscape at this site. Move over terrain and retry."));
		return;
	}
	PlaceTrainingEvent(*Type, Ground, Zone != nullptr);
	Output.Logf(TEXT("%s training site: %s (%s)."), *Cmd, *Ground.ImpactPoint.ToCompactString(), *Site);
}

bool UAeroDisasterSubsystem::StartRainLandslide(const FVector& Site)
{
	const auto* Living = GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>();
	if (Living && Living->IsRunning()) return true; // its own soil decides about landslides
	const auto* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>();
	FHitResult Ground;
	if (!bScenarioRunning || !Clock || !AAeroHighlandLandscape::TraceTerrain(*GetWorld(), Site, Ground)) return false;
	FRandomStream Stream(ScenarioSeed);
	const float Elapsed = Clock->GetSimulationSeconds() - ScenarioStartSimSeconds;
	if (!SpawnOne(EAeroDisasterType::Landslide, Ground.ImpactPoint, Elapsed, Stream)) return false;
	UE_LOG(LogAeroSentinel, Log, TEXT("Sustained soil wetness triggered a hillside landslide at %.1f simulation seconds."), Clock->GetSimulationSeconds());
	return true;
}

void UAeroDisasterSubsystem::ReleaseTrainingStream()
{
	if (UWorld* World = GetWorld()) World->GetTimerManager().ClearTimer(TerrainTimer);
	if (IsValid(TrainingStream)) TrainingStream->DestroyComponent();
	TrainingStream = nullptr;
	PendingType = EAeroDisasterType::None;
}

void UAeroDisasterSubsystem::CheckTrainingTerrain()
{
	FHitResult Ground;
	if (AAeroHighlandLandscape::TraceTerrain(*GetWorld(), PendingSite, Ground))
	{
		const EAeroDisasterType Type = PendingType;
		PlaceTrainingEvent(Type, Ground, true);
		ReleaseTrainingStream();
	}
	else if (!IsValid(TrainingStream) || FPlatformTime::Seconds() >= TerrainDeadline)
	{
		UE_LOG(LogAeroSentinel, Warning, TEXT("Training terrain unavailable at %s. Retry over loaded ground with here."),
			*PendingSite.ToCompactString());
		ReleaseTrainingStream();
	}
}

void UAeroDisasterSubsystem::PlaceTrainingEvent(EAeroDisasterType Type, const FHitResult& Ground, bool bInvestigate)
{
	UWorld* World = GetWorld();
	auto* Drone = Cast<AAeroDronePawn>(UGameplayStatics::GetActorOfClass(World, AAeroDronePawn::StaticClass()));
	const auto* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	if (!Drone || !Clock || !bScenarioRunning) return;
	FRandomStream Stream(ScenarioSeed);
	auto* Event = SpawnOne(Type, Ground.ImpactPoint, 0, Stream);
	if (!Event) return;
	if (TrainingEvent.IsValid()) TrainingEvent->Destroy();
	TrainingEvent = Event;
	Event->PeakSeverity = 1.0f;
	Event->TriggerDelaySimSeconds = Clock->GetSimulationSeconds() - ScenarioStartSimSeconds
		- Event->TriggerDurationSimSeconds - Event->DevelopDurationSimSeconds;
	if (bInvestigate)
	{
		if (auto* Patrol = World->GetSubsystem<UAeroPatrolSubsystem>())
		{
			FAeroAnomalyRequest Request;
			Request.RequestId = Event->GetName();
			Request.WorldLocation = Ground.ImpactPoint + FVector(0, 0, Drone->CruiseAltitude);
			Request.DwellSeconds = 15;
			Request.Priority = 1;
			Patrol->SubmitInvestigationRequest(Request);
		}
	}
	UE_LOG(LogAeroSentinel, Log, TEXT("Started training %s at peak at %s"),
		*AeroDisasterNames::TypeToName(Type), *Ground.ImpactPoint.ToCompactString());
}

void UAeroDisasterSubsystem::DestroyScenarioInstances(bool bDestroyRecorder)
{
	ReleaseTrainingStream();
	// Only the spawned set is destroyed: a hazard a designer placed in the level belongs to the level.
	TArray<TObjectPtr<AAeroDisasterActor>> ToDestroy = SpawnedInstances;
	SpawnedInstances.Reset();

	for (const TObjectPtr<AAeroDisasterActor>& Instance : ToDestroy)
	{
		if (IsValid(Instance))
		{
			Instance->Destroy();
		}
	}

	if (bDestroyRecorder && IsValid(SpawnedRecorder))
	{
		SpawnedRecorder->Destroy();
		SpawnedRecorder = nullptr;
	}

	Instances.RemoveAll([](const TObjectPtr<AAeroDisasterActor>& Entry) { return !IsValid(Entry); });

	if (auto* Living = GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>()) Living->Stop();
	bScenarioRunning = false;
}

FVector UAeroDisasterSubsystem::ResolveSpawnOrigin(EAeroZoneId PreferredZone, FRandomStream& Stream, const FVector& Anchor) const
{
	const UWorld* World = GetWorld();

	if (World)
	{
		if (const UAeroRegionSubsystem* Regions = World->GetSubsystem<UAeroRegionSubsystem>())
		{
			if (Regions->GetZoneVolume(PreferredZone) != nullptr)
			{
				const FVector Centre = Regions->GetZoneCenter(PreferredZone);
				const FVector Extent = Regions->GetZoneBounds(PreferredZone).GetExtent();

				// Jitter stays inside the zone but never wanders far enough to leave it.
				const float JitterX = FMath::Min(Extent.X * 0.4f, 4000.0f);
				const float JitterY = FMath::Min(Extent.Y * 0.4f, 4000.0f);

				return FVector(
					Centre.X + Stream.FRandRange(-JitterX, JitterX),
					Centre.Y + Stream.FRandRange(-JitterY, JitterY),
					Centre.Z);
			}
		}
	}

	// No zone volume for this family yet (a streamed World Partition cell that has not loaded, or a
	// level without zones). Place it on a ring close to the anchor and say exactly that, rather than
	// pretending the hazard is in a region it is not.
	UE_LOG(LogAeroSentinel, Warning,
		TEXT("No zone volume for %s; placing that disaster on the fallback ring around %s"),
		*UAeroRegionSubsystem::ZoneIdToName(PreferredZone), *Anchor.ToCompactString());

	const float Angle = Stream.FRandRange(0.0f, 2.0f * PI);
	const float Radius = Stream.FRandRange(8000.0f, 22000.0f);

	return FVector(
		Anchor.X + FMath::Cos(Angle) * Radius,
		Anchor.Y + FMath::Sin(Angle) * Radius,
		Anchor.Z);
}

TSubclassOf<AAeroDisasterActor> UAeroDisasterSubsystem::ResolveActorClass(EAeroDisasterType Type) const
{
	const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();
	switch (Type)
	{
	case EAeroDisasterType::Flood:
		return Settings->FloodActorClass.IsNull() ? AAeroFloodActor::StaticClass() : Settings->FloodActorClass.LoadSynchronous();
	case EAeroDisasterType::ForestFire:
		return Settings->FireActorClass.IsNull() ? AAeroFireActor::StaticClass() : Settings->FireActorClass.LoadSynchronous();
	case EAeroDisasterType::Landslide:
		return AAeroLandslideActor::StaticClass();
	case EAeroDisasterType::StructuralDamage:
		return AAeroStructureActor::StaticClass();
	case EAeroDisasterType::StormDamage:
		return AAeroStormDamageActor::StaticClass();
	case EAeroDisasterType::Avalanche:
		return AAeroAvalancheActor::StaticClass();
	case EAeroDisasterType::Earthquake:
		return Settings->EarthquakeActorClass.IsNull() ? AAeroEarthquakeActor::StaticClass() : Settings->EarthquakeActorClass.LoadSynchronous();
	default:
		return nullptr;
	}
}

AAeroDisasterActor* UAeroDisasterSubsystem::SpawnOne(EAeroDisasterType Type, const FVector& SpawnOrigin, float TriggerDelay, FRandomStream& Stream)
{
	UWorld* World = GetWorld();
	const TSubclassOf<AAeroDisasterActor> Class = ResolveActorClass(Type);
	if (!World || !Class)
	{
		return nullptr;
	}

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;

	FHitResult Ground;
	const bool bHasGround = AAeroHighlandLandscape::TraceTerrain(*World, SpawnOrigin, Ground);
	const FVector Origin = bHasGround ? Ground.ImpactPoint : SpawnOrigin;
	AAeroDisasterActor* Instance = World->SpawnActor<AAeroDisasterActor>(
		Class, FTransform(FRotator::ZeroRotator, Origin), Params);

	if (!Instance)
	{
		UE_LOG(LogAeroSentinel, Error, TEXT("Disaster scenario failed to spawn a %s at %s"),
			*AeroDisasterNames::TypeToName(Type), *SpawnOrigin.ToCompactString());
		return nullptr;
	}

	// Applied after spawn: the actor reads these every tick, so BeginPlay has already registered it.
	Instance->TriggerDelaySimSeconds = TriggerDelay;
	Instance->PeakSeverity = Stream.FRandRange(0.65f, 1.0f);
	if (auto* Slide = Cast<AAeroLandslideActor>(Instance); Slide && bHasGround)
	{
		const FVector Downhill = Ground.ImpactNormal.GetSafeNormal2D();
		FHitResult Toe;
		if (!Downhill.IsNearlyZero() && AAeroHighlandLandscape::TraceTerrain(*World,
			Origin + Downhill * Slide->SlideDistanceCm, Toe) && Toe.ImpactPoint.Z < Origin.Z)
		{
			const FVector Travel = Toe.ImpactPoint - Origin;
			Slide->SlideDirection = Travel.GetSafeNormal();
			Slide->SlideDistanceCm = Travel.Size();
		}
	}

	SpawnedInstances.Add(Instance);

	return Instance;
}
