// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroHazardDetectionSubsystem.h"

#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Stats/Stats.h"

#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Drone/AeroDronePawn.h"
#include "Sensors/AeroGasSensorComponent.h"
#include "Sensors/AeroRainfallSensorComponent.h"
#include "Sensors/AeroSeismicSensorComponent.h"
#include "Sensors/AeroSoilMoistureSensorComponent.h"
#include "Sensors/AeroWaterLevelSensorComponent.h"
#include "Sensors/AeroWeatherSensorComponent.h"
#include "World/AeroPatrolSubsystem.h"

namespace
{
	/** How many detections are kept for inspection before the oldest is dropped. */
	constexpr int32 MaxRetainedDetections = 128;

	/** Maps a measured value onto 0.5..1 as it runs from the threshold to four times the threshold. */
	float ConfidenceOver(float Measured, float Threshold)
	{
		if (Threshold <= KINDA_SMALL_NUMBER)
		{
			return 0.0f;
		}

		const float Ratio = Measured / Threshold;
		return FMath::Clamp(0.5f + 0.5f * (Ratio - 1.0f) / 3.0f, 0.0f, 1.0f);
	}

	/** Investigation priority per family: a quake outranks a fire, a fire outranks water. */
	int32 PriorityForFamily(EAeroDisasterType Type)
	{
		switch (Type)
		{
		case EAeroDisasterType::Earthquake:
			return 4;
		case EAeroDisasterType::ForestFire:
			return 3;
		case EAeroDisasterType::Landslide:
		case EAeroDisasterType::Avalanche:
			return 2;
		case EAeroDisasterType::Flood:
			return 1;
		default:
			return 0;
		}
	}
}

bool UAeroHazardDetectionSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void UAeroHazardDetectionSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	if (const UAeroSimClockSubsystem* Clock = InWorld.GetSubsystem<UAeroSimClockSubsystem>())
	{
		LastEvaluationSimSeconds = Clock->GetSimulationSeconds();
	}
}

TStatId UAeroHazardDetectionSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UAeroHazardDetectionSubsystem, STATGROUP_Tickables);
}

void UAeroHazardDetectionSubsystem::Tick(float DeltaSeconds)
{
	const UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>();
	if (!Clock)
	{
		return;
	}

	const double Now = Clock->GetSimulationSeconds();

	// Sustain is measured in simulation seconds, so a 60x time-lapse reaches a threshold in the same
	// simulated time a 1x run would, and the cooldown behaves identically at any multiplier.
	const double DeltaSim = FMath::Clamp(Now - LastEvaluationSimSeconds, 0.0, 10.0);
	LastEvaluationSimSeconds = Now;
	EvaluationDeltaSimSeconds = static_cast<float>(DeltaSim);

	if (EvaluationDeltaSimSeconds <= 0.0f)
	{
		return;
	}

	EvaluateDetections();
}

AAeroDronePawn* UAeroHazardDetectionSubsystem::ResolveDrone() const
{
	if (IsValid(Drone))
	{
		return Drone;
	}

	const UWorld* World = GetWorld();
	return World ? Cast<AAeroDronePawn>(UGameplayStatics::GetActorOfClass(World, AAeroDronePawn::StaticClass())) : nullptr;
}

void UAeroHazardDetectionSubsystem::SetDetectionEnabled(EAeroDisasterType Type, bool bEnabled)
{
	switch (Type)
	{
	case EAeroDisasterType::Flood:
		bFloodEnabled = bEnabled;
		break;
	case EAeroDisasterType::ForestFire:
		bFireEnabled = bEnabled;
		break;
	case EAeroDisasterType::Landslide:
		bLandslideEnabled = bEnabled;
		break;
	case EAeroDisasterType::Earthquake:
		bEarthquakeEnabled = bEnabled;
		break;
	default:
		break;
	}
}

bool UAeroHazardDetectionSubsystem::IsDetectionEnabled(EAeroDisasterType Type) const
{
	switch (Type)
	{
	case EAeroDisasterType::Flood:
		return bFloodEnabled;
	case EAeroDisasterType::ForestFire:
		return bFireEnabled;
	case EAeroDisasterType::Landslide:
		return bLandslideEnabled;
	case EAeroDisasterType::Earthquake:
		return bEarthquakeEnabled;
	case EAeroDisasterType::StormDamage:
	case EAeroDisasterType::Avalanche:
		return true;
	default:
		return false;
	}
}

void UAeroHazardDetectionSubsystem::GetDetections(TArray<FAeroHazardDetection>& OutDetections) const
{
	OutDetections = Detections;
}

void UAeroHazardDetectionSubsystem::ClearDetections()
{
	Detections.Reset();
	ConditionSeconds.Reset();
	LastDetectedSeconds.Reset();
}

void UAeroHazardDetectionSubsystem::EvaluateDetections()
{
	const UWorld* World = GetWorld();
	const UAeroSimClockSubsystem* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr;
	if (!World || !Clock || Clock->IsPaused())
	{
		return;
	}

	AAeroDronePawn* Pawn = ResolveDrone();
	if (Pawn == nullptr)
	{
		// No airframe means no instrument, so nothing can be detected. Not an error: the detector simply
		// has no measurements to work from yet.
		return;
	}

	// ------------------------------------------------------------------ flood: standing water
	if (bFloodEnabled)
	{
		bool bMet = false;
		float Confidence = 0.0f;
		FString Evidence;

		if (const UAeroWaterLevelSensorComponent* Sensor = Pawn->GetWaterLevelSensor())
		{
			if (Sensor->HasMeasuredDepth())
			{
				const float DepthCm = Sensor->GetLastMeasuredDepthCm();
				bMet = DepthCm >= FloodDepthThresholdCm;
				Confidence = bMet ? ConfidenceOver(DepthCm, FloodDepthThresholdCm) : 0.0f;
				Evidence = FString::Printf(TEXT("water_depth_cm_measured=%.1f threshold=%.1f"), DepthCm, FloodDepthThresholdCm);
			}
		}

		ApplyCondition(EAeroDisasterType::Flood, bMet, Confidence, Evidence);
	}

	// ------------------------------------------------------------------ forest fire: smoke or heat
	if (bFireEnabled)
	{
		bool bMet = false;
		float Confidence = 0.0f;
		FString Evidence;
		bool bSmoke = false;
		bool bHeat = false;

		if (const UAeroGasSensorComponent* Gas = Pawn->GetGasSensor())
		{
			if (Gas->HasMeasuredPm25())
			{
				const float Pm25 = Gas->GetLastMeasuredPm25UgPerM3();
				bSmoke = Pm25 >= FirePm25ThresholdUgPerM3;
				if (bSmoke)
				{
					Confidence = FMath::Max(Confidence, ConfidenceOver(Pm25, FirePm25ThresholdUgPerM3));
				}
				Evidence = FString::Printf(TEXT("pm25_measured=%.0f threshold=%.0f"), Pm25, FirePm25ThresholdUgPerM3);
			}
		}

		if (const UAeroWeatherSensorComponent* Weather = Pawn->GetWeatherSensor())
		{
			if (Weather->HasMeasuredTemperature())
			{
				const float TempC = Weather->GetLastMeasuredTemperatureC();
				bHeat = TempC >= FireTemperatureThresholdC;
				if (bHeat)
				{
					Confidence = FMath::Max(Confidence, ConfidenceOver(TempC, FireTemperatureThresholdC));
				}
				Evidence += FString::Printf(TEXT(" temperature_measured_c=%.1f threshold=%.1f"), TempC, FireTemperatureThresholdC);
			}
		}

		// Either channel can carry a fire: smoke travels far downwind, heat is only close to the flames.
		bMet = bSmoke || bHeat;
		ApplyCondition(EAeroDisasterType::ForestFire, bMet, bMet ? Confidence : 0.0f, Evidence);
	}

	// ------------------------------------------------------------------ landslide: wet-slope precursor
	if (bLandslideEnabled)
	{
		bool bMet = false;
		float Confidence = 0.0f;
		FString Evidence;

		const UAeroSoilMoistureSensorComponent* Soil = Pawn->GetSoilMoistureSensor();
		const UAeroRainfallSensorComponent* Rain = Pawn->GetRainfallSensor();
		if (Soil && Soil->HasMeasuredMoisture() && Rain && Rain->HasMeasuredRainfall())
		{
			const float Moisture = Soil->GetLastMeasuredMoistureFraction();
			const float Rainfall = Rain->GetLastMeasuredMmPerHour();

			// Both halves are required: wet soil on its own is every valley in the monsoon, and heavy rain on
			// drained ground does not fail a slope. It is the pair that is the precursor.
			bMet = Moisture >= LandslideMoistureThreshold && Rainfall >= LandslideRainfallThresholdMmPerHour;
			if (bMet)
			{
				Confidence = FMath::Min(
					ConfidenceOver(Moisture, LandslideMoistureThreshold),
					ConfidenceOver(Rainfall, LandslideRainfallThresholdMmPerHour));
			}
			Evidence = FString::Printf(TEXT("soil_moisture_measured=%.2f threshold=%.2f rainfall_measured_mm_h=%.1f threshold=%.1f"),
				Moisture, LandslideMoistureThreshold, Rainfall, LandslideRainfallThresholdMmPerHour);
		}

		ApplyCondition(EAeroDisasterType::Landslide, bMet, bMet ? Confidence : 0.0f, Evidence);
	}

	// ------------------------------------------------------------------ earthquake: seismic intensity
	if (bEarthquakeEnabled)
	{
		bool bMet = false;
		float Confidence = 0.0f;
		FString Evidence;

		if (const UAeroSeismicSensorComponent* Seismic = Pawn->GetSeismicSensor())
		{
			if (Seismic->HasMeasuredIntensity())
			{
				const float Intensity = Seismic->GetLastMeasuredIntensity();
				bMet = Intensity >= EarthquakeSeismicThreshold;
				Confidence = bMet ? ConfidenceOver(Intensity, EarthquakeSeismicThreshold) : 0.0f;
				Evidence = FString::Printf(TEXT("seismic_intensity_measured=%.3f threshold=%.3f"), Intensity, EarthquakeSeismicThreshold);
			}
		}

		ApplyCondition(EAeroDisasterType::Earthquake, bMet, bMet ? Confidence : 0.0f, Evidence);
	}
}

void UAeroHazardDetectionSubsystem::ApplyCondition(EAeroDisasterType Type, bool bConditionMet, float Confidence, const FString& Evidence)
{
	const UWorld* World = GetWorld();
	const UAeroSimClockSubsystem* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr;
	if (!Clock)
	{
		return;
	}

	if (!bConditionMet)
	{
		// The condition broke: the sustain clock restarts from nothing rather than surviving a gap.
		ConditionSeconds.Remove(Type);
		return;
	}

	float& Held = ConditionSeconds.FindOrAdd(Type);
	Held += EvaluationDeltaSimSeconds;

	if (Held < FMath::Max(TriggerSustainSimSeconds, 0.0f))
	{
		return;
	}

	const double Now = Clock->GetSimulationSeconds();
	const double* Last = LastDetectedSeconds.Find(Type);
	if (Last != nullptr && Now - *Last < DetectionCooldownSimSeconds)
	{
		return;
	}

	RegisterDetection(Type, Confidence, Evidence);
}

void UAeroHazardDetectionSubsystem::RegisterDetection(EAeroDisasterType Type, float Confidence, const FString& Evidence)
{
	UWorld* World = GetWorld();
	const UAeroSimClockSubsystem* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr;
	if (!World || !Clock)
	{
		return;
	}

	FAeroHazardDetection Detection;
	Detection.DisasterType = Type;
	Detection.Confidence = FMath::Clamp(Confidence, 0.0f, 1.0f);
	Detection.SimulationSeconds = Clock->GetSimulationSeconds();
	Detection.Evidence = Evidence;

	const AAeroDronePawn* Pawn = ResolveDrone();
	Detection.WorldLocation = Pawn ? Pawn->GetActorLocation() : FVector::ZeroVector;

	Detections.Add(Detection);
	if (Detections.Num() > MaxRetainedDetections)
	{
		Detections.RemoveAt(0, Detections.Num() - MaxRetainedDetections, EAllowShrinking::No);
	}

	LastDetectedSeconds.Add(Type, Detection.SimulationSeconds);

	// The sustain clock restarts after a detection, so the cooldown is the only thing holding the family
	// quiet rather than an ever-growing accumulator.
	ConditionSeconds.Remove(Type);

	OnHazardDetected.Broadcast(Detection);

	UE_LOG(LogAeroSentinel, Log, TEXT("DETECTED %s at %s (confidence %.2f, sim %.1f s): %s"),
		*AeroDisasterNames::TypeToName(Type), *Detection.WorldLocation.ToCompactString(),
		Detection.Confidence, Detection.SimulationSeconds, *Evidence);

	if (!bDispatchPatrol || Pawn == nullptr)
	{
		return;
	}

	if (UAeroPatrolSubsystem* Patrol = World->GetSubsystem<UAeroPatrolSubsystem>())
	{
		FAeroAnomalyRequest Request;
		Request.RequestId = FString::Printf(TEXT("detect_%s_%lld"),
			*AeroDisasterNames::TypeToName(Type), static_cast<int64>(FMath::RoundToInt64(Detection.SimulationSeconds * 100.0)));
		Request.WorldLocation = Detection.WorldLocation;
		Request.DwellSeconds = 15.0f;
		Request.Priority = PriorityForFamily(Type);
		Request.Source = TEXT("sensor_detection");
		Patrol->SubmitInvestigationRequest(Request);
	}
}
