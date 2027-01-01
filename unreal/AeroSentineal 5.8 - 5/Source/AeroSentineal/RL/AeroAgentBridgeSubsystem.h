// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "AeroAgentBridgeSubsystem.generated.h"

class AAeroDronePawn;
class FSocket;

/**
 * Step/reset control bridge between this simulation and an external training process.
 *
 * The airframe already exposes a reinforcement-learning API (external control, ApplyFlightCommand,
 * GetObservationVector, ResetEpisode, ComputeStepReward). What was missing was a transport: an
 * outside Python/Gym loop had no way to reach into the running simulation. This subsystem provides
 * that transport as two files under <Project>/Simulation/AgentBridge/:
 *
 *   action.json       written by the trainer, read here
 *   observation.json  written here, read by the trainer
 *
 * Protocol, one step:
 *   1. trainer writes action.json:  {"session": "<id>", "step": 1, "vx": 800, "vy": 0, "vz": 0, "yaw_rate": 15}
 *      or, at the start of an episode: {"session": "<new-id>", "step": 0,
 *       "reset": true, "scenario_seed": 123}
 *   2. this subsystem applies the action, advances the simulation for ActionDurationSeconds, then
 *      computes the reward and writes observation.json:
 *      {"session": "<id>", "step": 1, "state": 8, "pos": [..], "vel": [..], "yaw": .., "obs": [..],
 *       "reward": .., "terminated": false, "truncated": false, "step_duration_seconds": 0.1}
 *   3. trainer waits for "session" and "step" in observation.json to match, then reads it.
 *
 * A step id is echoed so the trainer never consumes a stale observation, and an unparsable action
 * file (still being written) is simply skipped until the next tick instead of being applied as 0.
 *
 * Files rather than sockets on purpose: it needs only the Json module this project already uses for
 * dataset records, it survives an editor restart, and a training run can be inspected after the fact
 * by looking at the last action and observation on disk.
 *
 * Long training runs spend most of each step waiting on those files, so `-AeroBridgePort=<port>` adds a
 * socket on 127.0.0.1 carrying the same JSON, one message per line. While a trainer is connected the
 * files are not read. The dashboard and its missions always use the files.
 */
UCLASS()
class AEROSENTINEAL_API UAeroAgentBridgeSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	/** True while a trainer or the dashboard flies the drone. */
	bool IsInControl() const { return !OwnerToken.IsEmpty(); }

	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	/** Start or stop polling the action file. Stopping also returns the airframe to its mission FSM. */
	UFUNCTION(BlueprintCallable, Category = "Aero|RL")
	void SetBridgeEnabled(bool bEnabled);

	UFUNCTION(BlueprintPure, Category = "Aero|RL")
	bool IsBridgeEnabled() const { return bBridgeEnabled; }

	/** Absolute path the trainer writes its action to. */
	UFUNCTION(BlueprintPure, Category = "Aero|RL")
	FString GetActionFilePath() const;

	/** Absolute path this subsystem writes the observation to. */
	UFUNCTION(BlueprintPure, Category = "Aero|RL")
	FString GetObservationFilePath() const;

	/** Steps processed since the last reset. */
	UFUNCTION(BlueprintPure, Category = "Aero|RL")
	int32 GetStepIndex() const { return StepIndex; }

protected:
	/** Poll for an action or complete the pending fixed-duration simulation transition. */
	void PollBridge();

	/** While a trainer holds the clock, looks for its next action every frame instead of at PollHz. */
	void WatchForAction();
	FDateTime WatchedActionStamp;
	bool bWatchingForAction = false;

	/** With -AeroBridgePort: answers the connected trainer, several steps per frame when nothing is rendered. */
	void OpenTrainerPort();
	void ServeTrainer();
	void CloseTrainer();
	/** Moves one complete line from the socket into TrainerAction. */
	bool ReceiveTrainerAction();
	void SendToTrainer(const FString& Message);

	FSocket* TrainerPort = nullptr;
	FSocket* Trainer = nullptr;
	TArray<uint8> TrainerBytes;
	FString TrainerAction;

	AAeroDronePawn* ResolveDrone();

	/**
	 * Several drones in one world: a training reset with "drones": N starts N - 1 more beside the dock's own,
	 * each from a docking station in a region of its own. A step then carries "fleet": [[vx, vy, vz, yaw_rate], ...], and the
	 * observation a "fleet" of the same length, whose entries have the same fields as the observation itself.
	 */
	void LaunchFleet(int32 Drones);
	void DismissFleet();

	UPROPERTY()
	TArray<TObjectPtr<AAeroDronePawn>> Fleet;

	void WriteObservation(int32 Step, const FString& Error = FString());
	void WriteHeartbeat(AAeroDronePawn& Drone);

	void ReleaseClock();

	FString SessionId;

	/** Poll the action file at this rate; policy actions are held for ActionDurationSeconds. */
	UPROPERTY(EditAnywhere, Category = "Aero|RL")
	bool bAutoStart = true;

	UPROPERTY(EditAnywhere, Category = "Aero|RL")
	float PollHz = 60.0f;

	UPROPERTY(EditAnywhere, Category = "Aero|RL", meta = (ClampMin = "0.02", ClampMax = "5.0"))
	float ActionDurationSeconds = 0.1f;

private:
	float GetStepDurationSeconds(const AAeroDronePawn* Drone) const;

	bool bBridgeEnabled = false;

	/** Contents consumed from the action file. Rapid writes may share a filesystem timestamp. */
	FString LastActionPayload;

	int32 StepIndex = 0;

	FString OwnerToken;
	FString InstanceId;
	FString ManagedRunId;
	FString CommandId;
	double LastHeartbeatSeconds = -100.0;
	/** Send instruments and hazards along with each observation, as an agent in the living world needs. */
	bool bReportWorld = false;
	/** First seed and number of world plans to send with the next observation. */
	FIntPoint PlanSeeds = FIntPoint::ZeroValue;
	bool bTargetReached = false;
	float ManagedSpeedMultiplier = 1.0f;
	float LastManagedStepSeconds = 0.05f;
	TMap<FString, int32> CaptureBaselines;

	double LastExchangeRealSeconds = 0.0;
	FDateTime LastExchangeUtc;
	FString ExpiredManagedSession;

	TArray<FString> UnsupportedScenarioParameters;

	TWeakObjectPtr<AAeroDronePawn> CachedDrone;

	FTimerHandle PollTimer;
};
