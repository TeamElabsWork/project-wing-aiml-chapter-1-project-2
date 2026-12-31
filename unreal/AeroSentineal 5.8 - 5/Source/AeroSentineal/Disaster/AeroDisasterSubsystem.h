// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "Core/AeroTypes.h"
#include "AeroDisasterSubsystem.generated.h"

class AAeroDisasterActor;
class AAeroGroundTruthRecorder;
class UWorldPartitionStreamingSourceComponent;
class FJsonObject;
struct FRandomStream;

/**
 * The disaster scenario engine: the single authority on what hazard is happening where.
 *
 * Responsibilities, deliberately narrow:
 *   - own the set of live instances and the scenario they belong to (start instant and seed);
 *   - answer "what is the truth at this world point" for the record writer, the sensors and the RL
 *     observation;
 *   - spawn a seeded scenario so a run needs no manual actor placement and an episode can be reset.
 *
 * It does NOT simulate hazards. Each instance advances itself from the simulation clock, so there is
 * no central update order to get wrong, and an instance added by hand to a level behaves exactly like
 * a spawned one.
 *
 * Queries walk the live instance list rather than a cached spatial index: there are a handful of
 * instances, so there is no invalidation bug to have, and a query returns the same answer in the
 * editor as during play.
 */
UCLASS()
class AEROSENTINEAL_API UAeroDisasterSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	//~ Begin UWorldSubsystem
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;
	virtual void OnWorldBeginPlay(UWorld& InWorld) override;
	virtual void Deinitialize() override;
	//~ End UWorldSubsystem

	// ---------------------------------------------------------------- instance registry

	/** Called by an instance on BeginPlay. Adds it to the query set; not owner of its lifetime. */
	void RegisterInstance(AAeroDisasterActor* Instance);

	/** Called by an instance on EndPlay. */
	void UnregisterInstance(AAeroDisasterActor* Instance);

	/** Snapshot of every live instance. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void GetInstances(TArray<FAeroDisasterInstance>& OutInstances) const;

	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	int32 GetInstanceCount() const;

	// ---------------------------------------------------------------- truth queries

	/**
	 * Dominant hazard truth at a world point. Returns false when the point is outside every live
	 * footprint, in which case OutGroundTruth.DisasterType is None and DisasterPhase is Idle.
	 *
	 * A point can sit in more than one footprint (a fire on a floodplain); the highest severity wins,
	 * which is the label a detector should be trained on.
	 */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	bool GetGroundTruthAtLocation(const FVector& WorldLocation, FAeroGroundTruth& OutGroundTruth) const;

	/**
	 * Every hazard whose footprint contains a world point, one entry per live instance, highest
	 * severity first.
	 *
	 * GetGroundTruthAtLocation answers "what is the dominant label here", which is the right question
	 * for a single-label detector but drops a co-located hazard: a fire burning on a floodplain resolves
	 * to whichever family is momentarily more severe, so the other family would never reach the dataset
	 * and a detector would be trained to call a real hazard background.
	 *
	 * An empty array means the point was inside no footprint - a verified negative when the sample was
	 * actually taken, not a missing label.
	 */
	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void GetGroundTruthsAtLocation(const FVector& WorldLocation, TArray<FAeroGroundTruth>& OutGroundTruths) const;

	/** Sum of every instance's atmospheric contribution at a world point. Never fails: no hazard is zero. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void GetEnvironmentalDeltaAt(const FVector& WorldLocation, FAeroEnvironmentalDelta& OutDelta) const;

	/**
	 * Sum of every instance's SURFACE temperature change at a world point, Celsius.
	 *
	 * Distinct from GetEnvironmentalDeltaAt, which is the air a sensor sits in. Burning ground is
	 * hundreds of degrees hotter than the air a metre above it, and a thermal camera images the surface,
	 * so the two fields cannot be the same number: a thermal frame built from the air field understates
	 * a fire by an order of magnitude, and one built from pixel brightness does not see the hazard at
	 * all unless it happens to be bright in visible light.
	 */
	void GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation, float& OutDeltaC) const;

	/**
	 * Evaluate every live instance at an explicit simulation instant.
	 *
	 * A sensor calls this before taking a sample so its label describes the instant of the sample, not
	 * whatever the last hazard tick happened to leave behind. This is what makes a label a pure function
	 * of simulation time, and therefore reproducible across frame rates and across a manual batch step.
	 */
	void SyncToSimTime(double SimulationSeconds);

	/** Nearest instance that is not Idle or Terminated. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	bool FindNearestInstance(const FVector& WorldLocation, FAeroDisasterInstance& OutInstance, float& OutDistanceCm) const;

	// ---------------------------------------------------------------- scenario control

	/**
	 * Destroy any running scenario and spawn a fresh one from Seed. Every instance's trigger delay,
	 * peak severity and position derive from the seed, so the same seed always rebuilds the same
	 * scenario and consecutive reinforcement-learning episodes can be made comparable or varied.
	 */
	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void StartScenario(int32 Seed);

	/** Put one hazard at a place as it is some seconds after it began, without a scenario around it. */
	AAeroDisasterActor* ShowHazard(EAeroDisasterType Type, const FVector& Where, float SecondsSinceStart);

	/** Whether the next scenarios get weather that develops by itself, with hazards that follow from it. */
	void SetLivingWorld(bool bEnabled) { bLivingWorld = bEnabled; }
	bool IsLivingWorld() const { return bLivingWorld; }
	/** What set off a hazard of the living world; empty for any other. */
	FString GetCause(const FString& InstanceId) const { return Causes.FindRef(InstanceId); }

	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void StopScenario();

	/** StopScenario followed by StartScenario: the episode boundary. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Disaster")
	void ResetScenario(int32 Seed);

	/** Files the next scenario under a run of its own, so a dataset can keep whole scenarios in one split. */
	void BeginNewRun();
	/**
	 * Normalised ground shaking at a world point, 0..1, summed over every live earthquake instance.
	 *
	 * Shaking is not the same field as a footprint: it reaches outside the rupture, so this is a
	 * separate query rather than another column of GetGroundTruthAtLocation. A point far from any
	 * earthquake reads exactly 0, which is a verified calm reading and not a missing one.
	 */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	float GetSeismicIntensityAtLocation(const FVector& Location) const;

	bool ApplyExperimentScenario(const FJsonObject& Scenario, const FString& RunId, FString& Error);
	float GetFloodDepthAtLocation(const FVector& Location) const;

	/** Handle the in-game training console, scoped to this play world. */
	void RunAnomalyCommand(const TArray<FString>& Args, FOutputDevice& Output);
	bool StartRainLandslide(const FVector& Site);

	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	bool IsScenarioRunning() const { return bScenarioRunning; }

	/** Simulation instant the running scenario started from, seconds. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	double GetScenarioStartSimSeconds() const { return ScenarioStartSimSeconds; }

	/** Unique id shared by every scenario episode captured during this Unreal play session. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	FString GetScenarioRunId() const { return ScenarioRunId; }

	/** Detach subsequent autonomous captures after the external experiment owner releases its lease. */
	void EndExperimentRecording(const FString& ExpectedRun);

	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	int32 GetScenarioSeed() const { return ScenarioSeed; }

	/**
	 * 0-based count of scenario starts in this play session. Two episodes can share a run id, and a
	 * record that carries only the seed cannot be told apart from its predecessor; this is the split key.
	 */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	int32 GetScenarioEpisodeIndex() const { return ScenarioEpisodeIndex; }

	/** Spawn the seeded scenario automatically when play begins. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	bool bAutoStartScenario = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	int32 DefaultScenarioSeed = 20260601;

	/** Spawn the ground-truth timeline recorder alongside the scenario. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	bool bSpawnGroundTruthRecorder = true;

private:
	/**
	 * Destroys the spawned instance set. bDestroyRecorder is false when the caller is restarting a
	 * scenario for a new episode: the timeline recorder spans the whole training run, and destroying it
	 * would truncate the run's ground truth at every episode boundary.
	 */
	void DestroyScenarioInstances(bool bDestroyRecorder);

	/** Spawns one concrete hazard. Returns null and logs when the class cannot be created. */
	AAeroDisasterActor* SpawnOne(EAeroDisasterType Type, const FVector& SpawnOrigin, float TriggerDelay, FRandomStream& Stream);
	TSubclassOf<AAeroDisasterActor> ResolveActorClass(EAeroDisasterType Type) const;

	/**
	 * Where a hazard of this family belongs. Uses the matching zone volume when the level has one, so
	 * hazards land in their own geography; falls back to a ring around the anchor and says so.
	 */
	FVector ResolveSpawnOrigin(EAeroZoneId PreferredZone, FRandomStream& Stream, const FVector& Anchor) const;

	/** Spawn what the current world plan has in store. */
	int32 SpawnPlannedHazards();
	void WatchLivingWorld(float DeltaSeconds);
	bool bLivingWorld = false;
	TMap<FString, FString> Causes;

	/** Every live instance, in registration order. */
	UPROPERTY()
	TArray<TObjectPtr<AAeroDisasterActor>> Instances;

	/** Only the instances this subsystem spawned, so StopScenario does not destroy hand-placed ones. */
	UPROPERTY()
	TArray<TObjectPtr<AAeroDisasterActor>> SpawnedInstances;

	TWeakObjectPtr<AAeroDisasterActor> TrainingEvent;

	void PlaceTrainingEvent(EAeroDisasterType Type, const FHitResult& Ground, bool bInvestigate);
	void CheckTrainingTerrain();
	void ReleaseTrainingStream();

	UPROPERTY(Transient)
	TObjectPtr<UWorldPartitionStreamingSourceComponent> TrainingStream;
	FTimerHandle TerrainTimer;
	EAeroDisasterType PendingType = EAeroDisasterType::None;
	FVector PendingSite = FVector::ZeroVector;
	double TerrainDeadline = 0;

	UPROPERTY()
	TObjectPtr<AAeroGroundTruthRecorder> SpawnedRecorder;

	UPROPERTY()
	bool bScenarioRunning = false;

	UPROPERTY()
	int32 ScenarioSeed = 0;

	UPROPERTY()
	int32 ScenarioEpisodeIndex = 0;

	/** Episodes started so far in this session; becomes the next ScenarioEpisodeIndex. */
	UPROPERTY()
	int32 NextEpisodeIndex = 0;

	UPROPERTY()
	FString ScenarioRunId;

	UPROPERTY()
	double ScenarioStartSimSeconds = 0.0;
};
