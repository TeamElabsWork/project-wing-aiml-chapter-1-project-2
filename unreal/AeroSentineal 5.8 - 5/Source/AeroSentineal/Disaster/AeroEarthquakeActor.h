// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "AeroEarthquakeActor.generated.h"


/**
 * Earthquake.
 *
 * The one family whose observable is not chemical or hydrological but mechanical: the ground shakes, and
 * what it shakes is measured as a normalised seismic intensity. A drone carries no seismometer in
 * reality, so the seismic channel here is a modelled instrument - it reads the same truth the rendered
 * rupture represents, with bias, noise and dropout, exactly like every other virtual sensor.
 *
 * Shaking reaches well past the visible rupture. SeismicRadiusMultiplier is what makes the quake
 * detectable from a standoff distance, the same way a fire is detectable downwind of its flames.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroEarthquakeActor : public AAeroDisasterActor
{
	GENERATED_BODY()

public:
	AAeroEarthquakeActor();

	/** Seismic intensity at the epicentre at full severity, 0..1. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Earthquake", meta = (ClampMin = "0.0", ClampMax = "1.0"))
	float PeakSeismicIntensity = 1.0f;

	/** How far the shaking reaches, as a multiple of the visible rupture radius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Earthquake")
	float SeismicRadiusMultiplier = 4.0f;

	/** Dust raised by the rupture and by settling structures, ug/m3 of PM2.5 at full severity. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Earthquake")
	float PeakPm25DeltaUgPerM3 = 260.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Earthquake")
	float PeakVisibilityLossFraction = 0.35f;

	/**
	 * Normalised seismic intensity this instance produces at a world point, 0..1.
	 *
	 * Zero when the instance is Idle or Terminated, and zero outside the shaking reach - an
	 * instrument far from the epicentre reads calm ground, which is a verified negative, not a
	 * missing reading.
	 */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster|Earthquake")
	float GetSeismicIntensityAtLocation(const FVector& WorldLocation) const;

	/** Distance the shaking reaches at the current severity, cm. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster|Earthquake")
	float GetSeismicReachCm() const;

	/** Truth whose footprint is the shaking reach, not the visible rupture. */
	virtual FAeroGroundTruth GetGroundTruthAtLocation(const FVector& WorldLocation) const override;

	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;

protected:
	virtual void DrawHazard() override;

private:
	/** A crack running out from the epicentre: its line on the ground, and the ground on both sides. */
	struct FCrack { TArray<FVector> Left, Middle, Right; float Width = 0.0f; };
	TArray<FCrack> Cracks;
	TArray<FVector> Rocks;
	UPROPERTY(Transient)
	TObjectPtr<class UProceduralMeshComponent> Ground;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Loose;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Dust;
	float DrawnReach = -1.0f, DrawnTrace = -1.0f;
};
