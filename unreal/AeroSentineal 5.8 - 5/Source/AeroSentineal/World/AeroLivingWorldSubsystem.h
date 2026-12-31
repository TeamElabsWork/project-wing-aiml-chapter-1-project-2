// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "Core/AeroTypes.h"
#include "AeroLivingWorldSubsystem.generated.h"

/** One square of the terrain around the dock: what a hazard needs to know about a place. */
struct FAeroTerrainCell
{
	FVector Ground = FVector::ZeroVector;
	/** Rise over run. */
	float Slope = 0.0f;
	/** Metres this square lies below its surroundings; negative on a ridge. */
	float HollowM = 0.0f;
	int32 Trees = 0;
	bool bBuilt = false;
	/** Whether the ground was found at all. */
	bool bValid = false;
};

/** A tree standing in the level. */
struct FAeroTree
{
	FVector Location = FVector::ZeroVector;
	TWeakObjectPtr<class UInstancedStaticMeshComponent> Kit;
	int32 Index = 0;
};

struct FAeroTerrainSurvey
{
	static constexpr int32 Side = 31;
	static constexpr double SpacingCm = 4000.0;
	FVector Centre = FVector::ZeroVector;
	TArray<FAeroTerrainCell> Cells;

	void Build(UWorld& World, const FVector& InCentre, const TArray<FAeroTree>& Trees);
	const FAeroTerrainCell& At(int32 X, int32 Y) const { return Cells[Y * Side + X]; }
};

/** How well a kind of hazard fits a place, 0 where it cannot happen. */
AEROSENTINEAL_API double AeroSuitability(EAeroDisasterType Type, const FAeroTerrainCell& Cell);

AEROSENTINEAL_API FAeroWeatherState AeroBlendWeather(const FAeroWeatherState& A, const FAeroWeatherState& B, float Alpha);

/** What the weather has done to the ground. Soil, Fuel and Snow run 0..1; River passes 1 in a flood. */
struct FAeroGroundState
{
	float Soil = 0.2f;	// water held by hillsides
	float Fuel = 0.3f;	// dryness of the vegetation
	float Snow = 0.0f;	// fresh snow lying on slopes
	float River = 0.0f;	// flow relative to the banks
};

struct FAeroWeatherLeg
{
	double Start = 0.0;
	double BlendSeconds = 1.0;
	EAeroWeatherPreset Preset = EAeroWeatherPreset::Clear;
	FAeroWeatherState State;
	bool bThunder = false;
};

struct FAeroPlannedHazard
{
	EAeroDisasterType Type = EAeroDisasterType::None;
	FVector Origin = FVector::ZeroVector;
	double Time = 0.0;
	float Severity = 1.0f;
	FString Cause;
};

struct FAeroLightningStrike
{
	double Time = 0.0;
	FVector Ground = FVector::ZeroVector;
};

/**
 * One stretch of weather and everything it brings about, worked out in advance from a seed.
 *
 * Soil, river, vegetation and snow respond to the weather step by step, and hazards arise from those:
 * so a landslide follows long rain on a steep slope, and anyone watching the rain can expect it.
 * Because the plan is computed up front, a scenario is the same at any speed and frame rate.
 */
struct AEROSENTINEAL_API FAeroWorldPlan
{
	int32 Seed = 0;
	double Horizon = 0.0;
	double StartHour = 9.0;
	/** Hours of weather that pass per simulated second. */
	double HoursPerSecond = 0.0;
	/** Where the wind blows to, measured from world X towards Y. */
	double WindHeading = 0.0;
	TArray<FAeroWeatherLeg> Legs;
	TArray<FAeroGroundState> Ground;	// one per second
	TArray<FAeroPlannedHazard> Hazards;
	TArray<FAeroLightningStrike> Strikes;

	FAeroWeatherState WeatherAt(double Time) const;
	const FAeroWeatherLeg& LegAt(double Time) const;
	FAeroGroundState GroundAt(double Time) const;
	double HourAt(double Time) const { return FMath::Fmod(StartHour + Time * HoursPerSecond, 24.0); }

	/** Previous continues an earlier stretch: same season, wind and time of day, same wet ground. */
	static FAeroWorldPlan Make(int32 Seed, double Horizon, const FAeroTerrainSurvey& Survey, const FAeroWorldPlan* Previous = nullptr);

private:
	int32 Season = 0;
};

/** Runs a world plan: weather, ground and the hazards they cause. Off for fixed experiment scenarios. */
UCLASS()
class AEROSENTINEAL_API UAeroLivingWorldSubsystem : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual bool DoesSupportWorldType(const EWorldType::Type WorldType) const override;

	/** Plan a new world from a seed, starting at a simulation instant. */
	const FAeroWorldPlan& Begin(int32 Seed, double StartSimSeconds);
	/** Length of a stretch from the next Begin on; 0 for the project setting. */
	void SetHorizon(double Seconds) { Horizon = Seconds; }
	double GetHorizon() const;
	/** Plan what follows once the current stretch has ended. */
	const FAeroWorldPlan& Continue();
	void Stop() { bRunning = false; }

	bool IsRunning() const { return bRunning; }
	const FAeroWorldPlan& GetPlan() const { return Plan; }
	/** The terrain around the docking station, surveyed on first use. */
	const FAeroTerrainSurvey& GetSurvey();
	/** Every tree of the level, for hazards that act on real trees. */
	const TArray<FAeroTree>& GetTrees();
	double GetStartSimSeconds() const { return StartSimSeconds; }
	/** Seconds into the current stretch. */
	double GetPlanTime() const;
	FAeroGroundState GetGroundState() const { return Plan.GroundAt(GetPlanTime()); }

private:
	TArray<FAeroTree> Trees;
	FAeroTerrainSurvey Survey;
	FAeroWorldPlan Plan;
	double StartSimSeconds = 0.0;
	double Horizon = 0.0;
	bool bRunning = false;
};
