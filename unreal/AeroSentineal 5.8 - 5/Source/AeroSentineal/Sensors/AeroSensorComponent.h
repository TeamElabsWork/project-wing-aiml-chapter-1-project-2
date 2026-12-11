// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Components/SceneComponent.h"
#include "AeroSensorComponent.generated.h"

class FJsonObject;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FAeroSensorSampleSignature, int32, SampleIndex, double, SimulationSeconds);

/**
 * Base class for every virtual sensor on the airframe.
 *
 * A sensor does NOT tick. It subscribes to UAeroSimClockSubsystem::OnTimeAdvanced and accumulates
 * simulation seconds. When one update crosses multiple intervals, the sensor samples the one
 * observable world state and carries the fractional remainder into the next interval.
 *
 * Derived classes implement CaptureSample() and call RegisterSample() once the measurement exists;
 * the sample index and the simulation timestamp are therefore stamped in one place.
 */
UCLASS(Abstract, ClassGroup = (Aero), meta = (BlueprintSpawnableComponent))
class AEROSENTINEAL_API UAeroSensorComponent : public USceneComponent
{
	GENERATED_BODY()

public:
	UAeroSensorComponent();

	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

	/** Folder name this sensor writes into under the dataset root. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	FString SensorName = TEXT("Sensor");

	/** Seconds of SIMULATION time between samples. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "0.01"))
	float CaptureIntervalSimSeconds = 5.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	bool bSensorEnabled = true;

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Sensor")
	int32 SampleCount = 0;

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Sensor")
	int32 SkippedCaptureCount = 0;

	/** Simulation time of the most recent sample, seconds. */
	UPROPERTY(BlueprintReadOnly, Category = "Aero|Sensor")
	double LastSampleSimSeconds = 0.0;

	/** Fired after every successful sample. The data layer subscribes to this rather than polling. */
	UPROPERTY(BlueprintAssignable, Category = "Aero|Sensor")
	FAeroSensorSampleSignature OnSampleTaken;

	UFUNCTION(BlueprintCallable, Category = "Aero|Sensor")
	void SetSensorEnabled(bool bEnabled);

	UFUNCTION(BlueprintPure, Category = "Aero|Sensor")
	bool IsSensorEnabled() const { return bSensorEnabled; }

	/**
	 * Simulation instant of the sample being captured right now.
	 *
	 * The clock hands the sensor one delta for the whole frame, but a step longer than the capture
	 * interval is several samples. Each one is stamped with the instant of its own interval rather
	 * than with the end of the step, which is what stops a table of files sharing one UTC second.
	 */
	double GetActiveSampleSimSeconds() const { return ActiveSampleSimSeconds; }

	const FJsonObject* GetLastMeasurement() const { return LastMeasurement.Get(); }

protected:
	/** Called when a sample is due and the world has advanced. */
	virtual void CaptureSample(double SimulationSeconds) PURE_VIRTUAL(UAeroSensorComponent::CaptureSample, );

	/** Stamp and broadcast a completed sample. Derived classes call this last. */
	void RegisterSample(double SimulationSeconds);
	void SetLastMeasurement(TSharedRef<FJsonObject> Measurement) const { LastMeasurement = Measurement; }

	UFUNCTION()
	void HandleSimTimeAdvanced(double SimulationSeconds, float DeltaSimSeconds);

	/** Sim seconds accumulated since the last sample. */
	double PendingSimSeconds = 0.0;

	/** Instant of the sample in progress; see GetActiveSampleSimSeconds(). */
	double ActiveSampleSimSeconds = 0.0;
	uint64 LastCaptureFrame = MAX_uint64;
	mutable TSharedPtr<FJsonObject> LastMeasurement;
};
