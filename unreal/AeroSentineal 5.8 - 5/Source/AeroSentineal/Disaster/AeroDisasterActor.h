// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Core/AeroTypes.h"
#include "AeroDisasterActor.generated.h"

class USceneComponent;
class AAeroWeatherDirector;

/**
 * One evolving hazard instance.
 *
 * The life cycle is a pure function of the simulation clock, never of frame time or of a timer:
 *
 *   Idle -> Triggered -> Developing -> Peak -> Receding -> Terminated
 *
 * so the same scenario seed replayed at 1x and at 60x produces the same severity at the same
 * simulated instant. That is the whole point of a ground-truth generator: a record written at
 * sim_seconds 400 must carry the same label in every run.
 *
 * An instance is two things at once and they are deliberately separated:
 *   - a physical footprint (AffectedRadiusCm, and a height/position the derived class owns), which
 *     the sensors can see rendered;
 *   - a truth block (GetGroundTruthAtLocation / GetEnvironmentalDeltaAt), which is what the dataset
 *     is labelled with and what the virtual sensors measure. The truth is produced here, not
 *     inferred from the rendered pixels, so a smoke plume that is culled for performance still
 *     reports the PM2.5 a real sensor would have read.
 *
 * Times are relative to the containing scenario's start (UAeroDisasterSubsystem), so resetting the
 * scenario for a new reinforcement-learning episode restarts every instance in step.
 */
UCLASS(Abstract, Blueprintable)
class AEROSENTINEAL_API AAeroDisasterActor : public AActor
{
	GENERATED_BODY()

public:
	AAeroDisasterActor();

	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	void AdvanceHazard(float DeltaSeconds);

	// ---------------------------------------------------------------- identity

	/** Unique id stamped into every record this instance labels. Defaults to the actor name. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	FString InstanceId;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Disaster")
	EAeroDisasterType DisasterType = EAeroDisasterType::None;

	// ---------------------------------------------------------------- life cycle, in SIMULATION seconds

	/** Sim seconds after the scenario start before this instance triggers. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float TriggerDelaySimSeconds = 0.0f;

	/** Length of the Triggered phase: the hazard exists but has barely any expression yet. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float TriggerDurationSimSeconds = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float DevelopDurationSimSeconds = 120.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float PeakDurationSimSeconds = 90.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float RecedeDurationSimSeconds = 180.0f;

	/** Severity held during the Peak phase, 0..1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PeakSeverity = 1.0f;

	// ---------------------------------------------------------------- footprint

	/** Footprint radius the instant it triggers, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float InitialRadiusCm = 1500.0f;

	/** Footprint radius at full severity, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster")
	float MaxRadiusCm = 9000.0f;

	// ---------------------------------------------------------------- live state

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Disaster")
	EAeroDisasterPhase Phase = EAeroDisasterPhase::Idle;

	/** PeakSeverity scaled by the position in the life cycle. */
	UPROPERTY(BlueprintReadOnly, Category = "Aero|Disaster")
	float Severity = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Disaster")
	float AffectedRadiusCm = 0.0f;

	/** Sim seconds since the instance triggered. Negative before it triggers. */
	UPROPERTY(BlueprintReadOnly, Category = "Aero|Disaster")
	double ElapsedSimSeconds = 0.0;

	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	FVector GetOrigin() const { return Origin; }

	/** 0..1 progress through the event, before PeakSeverity is applied. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	float GetSeverityFraction() const { return SeverityFraction; }

	/** Flattened copy of the live state, for queries and for the ground-truth timeline. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster")
	FAeroDisasterInstance MakeInstanceSnapshot() const;

	/**
	 * Centre of the live footprint, cm. The base hazard never moves; a landslide overrides this with
	 * the position its debris front has actually reached, so the truth follows the mass.
	 */
	virtual FVector GetFootprintCentre() const;

	/** Truth this instance contributes at a world point. DisasterType is None outside its footprint. */
	virtual FAeroGroundTruth GetGroundTruthAtLocation(const FVector& WorldLocation) const;

	/** Atmosphere this instance adds at a world point. Zero outside its influence. */
	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const;

	/**
	 * Change in SURFACE temperature (ground, canopy, water skin) at a world point, Celsius.
	 *
	 * Separate from GetEnvironmentalDeltaAt, which is the air. A thermal camera images the surface, so
	 * the two cannot share a number: flame-to-air is a fraction of flame-to-ground, and only the surface
	 * field makes a burning slope read as hot in a radiometric frame.
	 */
	virtual float GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const;

	/**
	 * Re-evaluate Phase / Severity / AffectedRadiusCm at an explicit simulation instant.
	 *
	 * Idempotent and order-independent: the result depends only on the instant and the scenario start,
	 * never on when this instance last ticked. A sensor calls it through the subsystem so a record's
	 * label describes the instant of the sample instead of whatever the frame order left behind.
	 */
	void EvaluateAt(double NowSimSeconds);

	/** Push the life cycle back to Idle so the instance can serve a fresh episode. */
	virtual void ResetForEpisode();

protected:
	/** Bring the world and the picture in line with Phase/Severity. Runs every slice of simulated time. */
	virtual void ApplyDisasterState();

	/** Draw the hazard as it is now. Called only while it is in progress and there is a renderer. */
	virtual void DrawHazard() {}

	/** Change the level itself, such as trees that fall; undone once bActive turns false. Runs without a renderer too. */
	virtual void ChangeWorld(bool bActive) {}

	/** Severity up to its peak and held from then on: what was broken stays broken while the event dies down. */
	float GetReachedSeverity() const;

	/** Seconds after the trigger at which severity first reaches a fraction of its peak. */
	double GetSecondsToSeverity(float Fraction) const;

	/** 1 until the last moments, then falling to 0, so that traces sink away instead of blinking out. */
	float GetTraceStrength() const;

	/** Horizontal wind, cm/s. */
	FVector GetWindVelocity() const;

	/**
	 * Footprint radius for a realised severity, cm.
	 *
	 * The base hazard scales its radius with severity, which is a drawing decision rather than a
	 * physical one. Each family overrides it with the law that actually governs its extent: a flood
	 * front advances at shallow-water wave celerity, a fire front at a wind-driven rate of spread, a
	 * landslide at the run-out its drop height allows. That is what makes the footprint a measurement
	 * instead of an animation curve, and it is what lets a model learn extent from weather.
	 */
	virtual float ComputeAffectedRadiusCm(float InSeverity) const;

	/**
	 * Seconds the leading edge has been advancing: from the trigger to the end of the peak hold.
	 *
	 * A front does not keep travelling once the event stops being fed; what it deposited stays where it
	 * landed while only the intensity decays. Clamping here is what keeps the extent monotonic and the
	 * whole thing a pure function of the instant.
	 */
	double GetFrontAdvanceSeconds() const;

	/** Re-read wind and precipitation for this evaluation. Cheap: the director is cached once. */
	void SampleEnvironmentForcing();

	/** The level's weather director, or null when the level has none. */
	const AAeroWeatherDirector* GetWeatherDirector() const;

	/** Wind at the last evaluation, m/s. */
	float EnvironmentWindMps = 0.0f;

	/** Precipitation at the last evaluation, mm/h. */
	float EnvironmentPrecipitationMmPerHour = 0.0f;

	/** 1 at the footprint centre, 0 at its edge, 0 outside. Ignores PeakSeverity. */
	float RadialFalloff(const FVector& WorldLocation) const;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Disaster")
	TObjectPtr<USceneComponent> SceneRoot;

	/** Spawn location, cached once: the actor itself never moves. */
	FVector Origin = FVector::ZeroVector;

	/** 0..1 progress through the event, before PeakSeverity is applied. */
	float SeverityFraction = 0.0f;

	/** Scenario origin in simulation seconds, re-read each tick because a new episode moves it. */
	double ScenarioStartSimSeconds = 0.0;

private:
	/** Tick path: reads the clock, evaluates, and logs a phase transition once. */
	void UpdateLifecycle();

	/** Re-reads the scenario start, which moves when an episode is reset. */
	void RefreshScenarioStart();

	/** Last phase written to the log, so a transition is reported once rather than every tick. */
	EAeroDisasterPhase LoggedPhase = EAeroDisasterPhase::Idle;

	/**
	 * Cached lookup of the level's weather director.
	 *
	 * Cached because EvaluateAt runs many times per frame's worth of queries - once per sensor sample and
	 * once per annotation query - and a world actor search in that path would dominate the whole capture.
	 */
	mutable TWeakObjectPtr<AAeroWeatherDirector> CachedWeatherDirector;

	/** True once the world has been searched, whether or not a director was found. */
	mutable bool bWeatherDirectorSearched = false;
};
