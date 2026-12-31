// Copyright AeroSentinel. All Rights Reserved.

#include "Sensors/AeroSoilMoistureSensorComponent.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Sensors/AeroRecordWriter.h"
#include "World/AeroWeatherDirector.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroLivingWorldSubsystem.h"

namespace
{
	constexpr int32 SaltNoise = 23;
	constexpr int32 SaltDropout = 94;
}

UAeroSoilMoistureSensorComponent::UAeroSoilMoistureSensorComponent()
{
	SensorName = TEXT("SoilMoisture");
	CaptureIntervalSimSeconds = 5.0f;
}

void UAeroSoilMoistureSensorComponent::CaptureSample(double SimulationSeconds)
{
	TSharedRef<FJsonObject> Root = AeroRecord::BuildBaseRecord(this, SimulationSeconds);

	float RainfallMmPerHour = 0.0f;
	if (const UWorld* World = GetWorld())
	{
		if (const AAeroWeatherDirector* Weather = Cast<AAeroWeatherDirector>(
			UGameplayStatics::GetActorOfClass(World, AAeroWeatherDirector::StaticClass())))
		{
			RainfallMmPerHour = FMath::Max(0.0f, Weather->GetWeatherState().PrecipitationMmPerHour);
		}
	}

	FAeroGroundTruth FloodTruth;
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			Disasters->GetGroundTruthAtLocation(GetComponentLocation(), FloodTruth);
		}
	}

	const float FloodContribution = FMath::Clamp(FloodTruth.WaterDepthCm / 1000.0f, 0.0f, 1.0f);
	bool bGully = false;
	double StoredMm = 0, Wetness = 0;
	const auto* Hills = AAeroHighlandLandscape::ForWorld(GetWorld());
	const bool bRetained = Hills && Hills->SampleSurfaceWater(GetComponentLocation(), bGully, StoredMm, Wetness);
	float RainContribution = bRetained ? (1 - DrySoilFraction) * Wetness : RainfallMmPerHour * RainSaturationGainPerMm;
	const auto* Living = GetWorld() ? GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>() : nullptr;
	if (Living && Living->IsRunning()) RainContribution = (1 - DrySoilFraction) * Living->GetGroundState().Soil;
	const float GroundTruthMoisture = FMath::Clamp(
		DrySoilFraction + RainContribution + FloodContribution * 0.5f,
		0.0f, 1.0f);
	const bool bDropped = AeroRecord::DeterministicFraction(this, SimulationSeconds, SaltDropout) < DropoutProbability;

	TSharedRef<FJsonObject> Soil = MakeShared<FJsonObject>();
	if (bRetained)
	{
		Soil->SetStringField(TEXT("surface_store"), bGully ? TEXT("gully") : TEXT("slope"));
		Soil->SetNumberField(TEXT("retained_water_mm"), StoredMm);
	}
	Soil->SetBoolField(TEXT("dropout"), bDropped);
	Soil->SetNumberField(TEXT("soil_moisture_fraction_ground_truth"), GroundTruthMoisture);
	Soil->SetNumberField(TEXT("rainfall_mm_per_hour_ground_truth"), RainfallMmPerHour);
	Soil->SetNumberField(TEXT("flood_water_depth_cm_ground_truth"), FloodTruth.WaterDepthCm);
	Soil->SetNumberField(TEXT("sensor_bias_fraction"), SensorBiasFraction);
	Soil->SetNumberField(TEXT("sensor_sigma_fraction"), SensorNoiseSigmaFraction);
	Soil->SetNumberField(TEXT("dropout_probability"), DropoutProbability);
	if (!bDropped)
	{
		const float MeasuredMoisture = FMath::Clamp(
			GroundTruthMoisture + SensorBiasFraction
			+ AeroRecord::GaussianSample(this, SimulationSeconds, SaltNoise) * SensorNoiseSigmaFraction,
			0.0f, 1.0f);
		Soil->SetNumberField(TEXT("soil_moisture_fraction_measured"), MeasuredMoisture);

		// Held for the detection layer, which asks what the instrument last read rather than
		// re-deriving it: a detector that recomputed the truth would detect the simulation.
		LastMeasuredMoistureFraction = MeasuredMoisture;
		bHasMeasuredMoisture = true;
	}

	Root->SetObjectField(TEXT("soil_moisture"), Soil);
	SetLastMeasurement(Soil);

	if (bWriteRecordsToDisk)
	{
		AeroRecord::SaveRecordAsync(Root, AeroRecord::BuildSensorDirectory(this), AeroRecord::BuildBaseFileName(this));
	}

	RegisterSample(SimulationSeconds);
}
