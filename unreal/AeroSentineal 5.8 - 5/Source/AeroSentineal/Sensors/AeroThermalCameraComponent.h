// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Sensors/AeroRgbCameraComponent.h"
#include "AeroThermalCameraComponent.generated.h"

/**
 * Simulated thermal channel.
 *
 * Shares the RGB capture pipeline (same cadence, same annotation writer) and differs in two ways:
 *
 *  1. The image is a TEMPERATURE FIELD, not a recoloured photograph. For every pixel the camera
 *     intersects that pixel's ray with the ground under the airframe and asks the disaster engine for
 *     the surface temperature change there, giving
 *
 *         ambient air (weather director) + hazard surface field, or ambient - sky depression
 *
 *     for a ray that leaves the ground. A burning slope is therefore hot because the hazard model
 *     says the ground is burning, not because it happened to be bright in visible light: the earlier
 *     version mapped the rendered frame's luminance onto the palette, so a fire was only visible if
 *     it was pale and a white roof was as hot as a flame.
 *
 *     Two files come out of the one field: <frame>.png in a cold/mid/hot palette with automatic gain
 *     (what a camera display shows), and <frame>_radiometric.png, a 16-bit grayscale PNG carrying the
 *     temperatures themselves as temperature_c = raw / 100 - 40. The palette frame is rendered FROM the
 *     field, so the picture and the numbers cannot contradict each other.
 *
 *     Limits, stated rather than hidden: the ground is modelled as a plane at the height under the
 *     camera, so relief across the view is not resolved, and sky is a fixed depression below ambient.
 *
 *  2. The reading. Every sample records ambient air temperature as ground truth (from the weather
 *     director) plus a simulated measurement: ground truth + a fixed sensor bias + gaussian noise,
 *     with an occasional dropout. The noise is seeded from the sample index and the simulation
 *     instant, so a run reproduces exactly - which is what makes a measured/ground-truth pair
 *     usable as a training label.
 */
UCLASS(ClassGroup = (Aero), meta = (BlueprintSpawnableComponent))
class AEROSENTINEAL_API UAeroThermalCameraComponent : public UAeroRgbCameraComponent
{
	GENERATED_BODY()

public:
	UAeroThermalCameraComponent();

	/** Palette entry for the coldest end of the range (linear). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	FLinearColor ColdColor = FLinearColor(0.00335f, 0.01298f, 0.10462f, 1.0f);

	/** Palette entry for mid luminance (linear). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	FLinearColor MidColor = FLinearColor(0.2706f, 0.0242f, 0.1471f, 1.0f);

	/** Palette entry for the hottest end of the range (linear). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	FLinearColor HotColor = FLinearColor(1.0f, 0.8961f, 0.3515f, 1.0f);

	/** Constant offset of the simulated sensor reading, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	float SensorBiasCelsius = 0.25f;

	/** Standard deviation of the simulated sensor noise, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	float SensorNoiseSigmaCelsius = 0.8f;

	/** Probability that a sample is lost entirely, 0..1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float DropoutProbability = 0.02f;

	/** How much colder than ambient a ray that misses the ground (open sky) reads, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	float SkyDepressionCelsius = 25.0f;

	/** Per-pixel sensor noise (NETD-like), Celsius, one sigma. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal", meta = (ClampMin = "0.0"))
	float PixelNoiseSigmaCelsius = 0.1f;

	/** Rays longer than this are treated as sky rather than intersected with the ground, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	float MaxGroundRangeCm = 300000.0f;

	/** Stretch the palette over each frame's own min..max, as a real camera display does. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	bool bAutoGain = true;

	/** Palette range when automatic gain is off, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	float FixedDisplayMinCelsius = -10.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	float FixedDisplayMaxCelsius = 150.0f;

	/** Write the 16-bit radiometric PNG beside the palette frame. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor|Thermal")
	bool bWriteRadiometric = true;

	/** Most recent non-dropped ambient reading, Celsius. */
	UFUNCTION(BlueprintPure, Category = "Aero|Sensor")
	float GetLastMeasuredAmbientC() const { return LastMeasuredAmbientC; }

protected:
	virtual void CaptureSample(double SimulationSeconds) override;

	virtual void ConfigureFrame(FImageWriteTask& Image) const override;

	virtual void AddSensorFields(TSharedRef<class FJsonObject> Root, double SimulationSeconds) const override;

	/**
	 * Builds the per-pixel temperature field for this instant and writes the radiometric PNG.
	 *
	 * Runs before the base class captures, because AddSensorFields (called inside the base) copies this
	 * frame's statistics into the record and because the radiometric file must carry the same base name
	 * as the frame it belongs to.
	 */
	void BuildRadiometricFrame(double SimulationSeconds);

	mutable float LastMeasuredAmbientC = 0.0f;

	/** The field this frame was built from, reused by ConfigureFrame to render the palette image. */
	TArray<float> LastTemperatures;

	float LastFrameMinC = 0.0f;
	float LastFrameMaxC = 0.0f;
	float LastFrameMeanC = 0.0f;
	FString LastRadiometricFile;
	FString LastRadiometricStatus;
};
