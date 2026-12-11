// Copyright AeroSentinel. All Rights Reserved.

#include "Sensors/AeroSeismicSensorComponent.h"

#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Sensors/AeroRecordWriter.h"

namespace
{
	constexpr int32 SaltNoise = 24;
	constexpr int32 SaltDropout = 95;
}

UAeroSeismicSensorComponent::UAeroSeismicSensorComponent()
{
	SensorName = TEXT("Seismic");
	CaptureIntervalSimSeconds = 5.0f;
}

void UAeroSeismicSensorComponent::CaptureSample(double SimulationSeconds)
{
	TSharedRef<FJsonObject> Root = AeroRecord::BuildBaseRecord(this, SimulationSeconds);

	float GroundTruthIntensity = 0.0f;
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			GroundTruthIntensity = Disasters->GetSeismicIntensityAtLocation(GetComponentLocation());
		}
	}

	const bool bDropped = AeroRecord::DeterministicFraction(this, SimulationSeconds, SaltDropout) < DropoutProbability;

	TSharedRef<FJsonObject> Seismic = MakeShared<FJsonObject>();
	Seismic->SetBoolField(TEXT("dropout"), bDropped);
	Seismic->SetStringField(TEXT("intensity_units"), TEXT("normalised 0-1; 1 is the epicentre at full severity"));
	Seismic->SetNumberField(TEXT("seismic_intensity_ground_truth"), GroundTruthIntensity);
	Seismic->SetNumberField(TEXT("sensor_bias_intensity"), SensorBiasIntensity);
	Seismic->SetNumberField(TEXT("sensor_sigma_intensity"), SensorNoiseSigmaIntensity);
	Seismic->SetNumberField(TEXT("dropout_probability"), DropoutProbability);
	if (!bDropped)
	{
		const float MeasuredIntensity = FMath::Clamp(
			GroundTruthIntensity + SensorBiasIntensity
			+ AeroRecord::GaussianSample(this, SimulationSeconds, SaltNoise) * SensorNoiseSigmaIntensity,
			0.0f, 1.0f);
		Seismic->SetNumberField(TEXT("seismic_intensity_measured"), MeasuredIntensity);

		LastMeasuredIntensity = MeasuredIntensity;
		bHasMeasuredIntensity = true;
	}

	Root->SetObjectField(TEXT("seismic"), Seismic);

	if (bWriteRecordsToDisk)
	{
		AeroRecord::SaveRecordAsync(Root, AeroRecord::BuildSensorDirectory(this), AeroRecord::BuildBaseFileName(this));
	}

	RegisterSample(SimulationSeconds);
}
