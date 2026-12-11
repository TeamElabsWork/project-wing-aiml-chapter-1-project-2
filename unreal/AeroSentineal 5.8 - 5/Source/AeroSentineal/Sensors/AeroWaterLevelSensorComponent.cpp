// Copyright AeroSentinel. All Rights Reserved.

#include "Sensors/AeroWaterLevelSensorComponent.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Sensors/AeroRecordWriter.h"

namespace
{
	constexpr int32 SaltNoise = 21;
	constexpr int32 SaltDropout = 92;
	constexpr double ScheduleEpsilonSeconds = 1.0e-6;
}

UAeroWaterLevelSensorComponent::UAeroWaterLevelSensorComponent()
{
	SensorName = TEXT("WaterLevel");
	CaptureIntervalSimSeconds = 5.0f;
}

void UAeroWaterLevelSensorComponent::ResetScenarioNoise(int32 Seed)
{
	ScenarioNoise.Initialize(Seed);
	bUseScenarioNoise = true;
}

void UAeroWaterLevelSensorComponent::CaptureSample(double SimulationSeconds)
{
	TSharedRef<FJsonObject> Root = AeroRecord::BuildBaseRecord(this, SimulationSeconds);

	FAeroGroundTruth GroundTruth;
	double ScenarioSeconds = SimulationSeconds;
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			Disasters->GetGroundTruthAtLocation(GetComponentLocation(), GroundTruth);
			ScenarioSeconds -= Disasters->GetScenarioStartSimSeconds();
			GroundTruth.WaterDepthCm = Disasters->GetFloodDepthAtLocation(GetComponentLocation());
		}
	}

	const float GroundTruthDepthCm = FMath::Max(0.0f, GroundTruth.WaterDepthCm);
	const float Draw = bUseScenarioNoise ? ScenarioNoise.GetFraction() :
		AeroRecord::DeterministicFraction(this, SimulationSeconds, SaltDropout);
	const double ScheduleSeconds = ScenarioSeconds + ScheduleEpsilonSeconds;
	const bool bOutage = OutageStartScenarioSeconds >= 0 && ScheduleSeconds >= OutageStartScenarioSeconds &&
		ScheduleSeconds < OutageEndScenarioSeconds;
	const bool bDropped = bOutage || Draw < DropoutProbability;

	TSharedRef<FJsonObject> Water = MakeShared<FJsonObject>();
	Water->SetBoolField(TEXT("dropout"), bDropped);
	Water->SetNumberField(TEXT("water_depth_cm_ground_truth"), GroundTruthDepthCm);
	Water->SetNumberField(TEXT("sensor_bias_cm"), SensorBiasCm);
	Water->SetNumberField(TEXT("sensor_sigma_cm"), SensorNoiseSigmaCm);
	Water->SetNumberField(TEXT("dropout_probability"), DropoutProbability);
	if (!bDropped)
	{
		const float Noise = bUseScenarioNoise
			? FMath::Sqrt(-2.0f * FMath::Loge(FMath::Max(ScenarioNoise.GetFraction(), 1.0e-6f))) *
			  FMath::Cos(2.0f * PI * ScenarioNoise.GetFraction())
			: AeroRecord::GaussianSample(this, SimulationSeconds, SaltNoise);
		const float MeasuredDepthCm = FMath::Max(0.0f,
			GroundTruthDepthCm + SensorBiasCm + Noise * SensorNoiseSigmaCm);
		Water->SetNumberField(TEXT("water_depth_cm_measured"), MeasuredDepthCm);

		// Held for the detection layer, which asks what the instrument last read rather than re-deriving
		// it: a detector that recomputes the truth would detect the simulation, not the measurement.
		LastMeasuredDepthCm = MeasuredDepthCm;
		bHasMeasuredDepth = true;

		Water->SetNumberField(TEXT("confidence"), FMath::Clamp(1.0f - DropoutProbability, 0.0f, 1.0f));
	}

	Root->SetObjectField(TEXT("water_level"), Water);
	SetLastMeasurement(Water);

	if (bWriteRecordsToDisk)
	{
		AeroRecord::SaveRecordAsync(Root, AeroRecord::BuildSensorDirectory(this), AeroRecord::BuildBaseFileName(this));
	}

	RegisterSample(SimulationSeconds);
}
