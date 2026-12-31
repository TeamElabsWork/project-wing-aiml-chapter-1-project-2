// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "AeroFireActor.generated.h"

class UStaticMeshComponent;
class UPointLightComponent;

/**
 * Forest fire.
 *
 * The only hazard whose influence reaches well past its own footprint: the flames are confined to the
 * burning area, but the smoke plume carries PM2.5 and kills visibility over a much wider radius. That
 * asymmetry is the point - a policy can detect the fire from clear air downwind long before it can
 * see flames, exactly as a real sensor package would.
 *
 * The rendered flame is a lit core plus a point light rather than a particle system, so the thermal
 * capture sees a genuinely hot object in the scene instead of a sprite composited afterwards.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroFireActor : public AAeroDisasterActor
{
	GENERATED_BODY()

public:
	AAeroFireActor();

	/** Air temperature added at the centre of the flames at full severity, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakTemperatureDeltaC = 180.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakCo2DeltaPpm = 900.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakPm25DeltaUgPerM3 = 850.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakVisibilityLossFraction = 0.85f;

	/** How far the smoke reaches, as a multiple of the burning footprint radius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float SmokeRadiusMultiplier = 2.2f;

	/**
	 * Head-fire rate of spread at full severity in still air, cm/s.
	 *
	 * The burning front advances into unburnt fuel at a rate the fire itself sets, not by being scaled
	 * outward from a radius. Roughly 1.7 km/h at its peak - a moderate surface fire in dry fuel.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakHeadSpreadCmPerSec = 47.0f;

	/**
	 * Fractional increase in spread rate per m/s of wind.
	 *
	 * Wind is the dominant driver of a surface fire's spread: it tilts the flame into unburnt fuel and
	 * carries embers ahead of the front. 0.12 makes a 10 m/s wind roughly double the rate of spread.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float WindSpreadFactorPerMps = 0.12f;

	/**
	 * Rise of the burning SURFACE above ambient at full severity at the centre, Celsius.
	 *
	 * Far larger than PeakTemperatureDeltaC because it is a different quantity: the air a metre above
	 * the flames is a fraction as hot as the ground that is on fire, and a thermal camera images the
	 * ground. This is what makes the fire visible in a radiometric frame without reference to its colour.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakSurfaceTemperatureDeltaC = 350.0f;

	/** Light emitted at the centre at full severity, lumens. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Fire")
	float PeakLightIntensityLumens = 20000.0f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Disaster|Fire")
	TObjectPtr<UPointLightComponent> FireLight;

	virtual FAeroGroundTruth GetGroundTruthAtLocation(const FVector& WorldLocation) const override;
	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;
	virtual float GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const override;

protected:
	virtual void DrawHazard() override;
	virtual void ChangeWorld(bool bActive) override;
	virtual float ComputeAffectedRadiusCm(float InSeverity) const override;

private:
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Flames;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Smoke;
	/** What can burn: the trees within reach and undergrowth between them, nearest first. */
	TArray<FVector> Fuel;
	bool bGroundBurnt = false;
};
