// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "AeroFloodActor.generated.h"


/**
 * River / floodplain inundation.
 *
 * One waterline drives both the picture and the numbers: the rendered disc sits at GetWaterSurfaceZ(),
 * and the depth reported at any point is that height minus the ground there. An RGB frame of the flood
 * and the water_depth_cm in its record therefore cannot disagree, and a rise that stands above the
 * waterline reads dry instead of being flooded to the same depth as the valley floor.
 *
 * A flood is the slow hazard of the four - it develops over minutes and recedes over more, which is
 * what makes it the natural target for a policy that has to patrol a large area and come back later
 * to see whether a river has broken its banks.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroFloodActor : public AAeroDisasterActor
{
	GENERATED_BODY()

public:
	AAeroFloodActor();

	/** Standing water depth at full severity, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float PeakWaterDepthCm = 400.0f;

	/**
	 * How fast the waterline spreads across the floodplain at full severity, cm/s.
	 *
	 * A flood front is not drawn outward, it propagates: shallow-water theory puts the wave celerity at
	 * sqrt(g * depth), so a deep inundation reaches further in the same time than a shallow one. This is
	 * that celerity at the design depth, in the units the front actually moves in.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float PeakFrontSpeedCmPerSec = 35.0f;

	/**
	 * Rain intensity the authored hydrograph already assumes, mm/h.
	 *
	 * The life cycle models the catchment flood: rain that fell upstream and is now arriving. Below this
	 * intensity nothing is added, so an existing scenario keeps the depth it was authored with.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float DesignStormMmPerHour = 10.0f;

	/** Depth the local storm adds directly on top of the flood at full severity, as a fraction of PeakWaterDepthCm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float DirectRainfallDepthFraction = 0.25f;

	/** Cooling the water puts on the air above it at full severity, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float PeakCoolingCelsius = 4.0f;

	/** Cooling the water skin itself shows to a thermal camera at full severity, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Flood")
	float SurfaceCoolingCelsius = 3.0f;

	/**
	 * Absolute height of the water surface, cm.
	 *
	 * This is the flood's physics: one waterline for the whole inundation, with the depth at any point
	 * being the waterline minus the ground there. Reporting one depth everywhere instead makes water
	 * climb a hillside, which a water-level sensor will contradict the moment the drone flies over it.
	 *
	 * Rain falling on the inundation adds to it directly, on top of the catchment hydrograph the life
	 * cycle already models - which is what couples water depth to the precipitation sensor's reading
	 * instead of leaving the two channels independent.
	 */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster|Flood")
	float GetWaterSurfaceZ() const;

	/**
	 * Height of the water surface over a point. Level on a floodplain; on a mountainside the water is
	 * running, so its surface falls with the ground instead of standing out from the slope as a shelf.
	 */
	double GetWaterSurfaceZAt(const FVector& WorldLocation) const;

	/** Whether water can have run from the source to this point without climbing over higher ground. */
	bool IsReachedByWater(const FVector& WorldLocation) const;

	virtual FAeroGroundTruth GetGroundTruthAtLocation(const FVector& WorldLocation) const override;
	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;
	virtual float GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const override;

protected:
	virtual void DrawHazard() override;
	virtual float ComputeAffectedRadiusCm(float InSeverity) const override;

private:
	/** Work out how high the water must stand before it spills over to each point of the valley. */
	void SurveyValley() const;
	static constexpr int32 GridSide = 73;
	static constexpr double GridCm = 400.0;
	mutable TArray<float> SpillDepth;	// cm of water at the source needed to reach each grid point
	mutable TArray<float> BedZ;
	UPROPERTY(Transient)
	TObjectPtr<class UProceduralMeshComponent> Water;
	double DrawnAt = -1.0;

	/** Rise of the ground per unit distance east-west and north-south around Origin; zero where it is near level. */
	FVector2D GetBedGrade() const;
	mutable FVector2D BedGrade = FVector2D::ZeroVector;
	mutable FVector GradedOrigin = FVector(TNumericLimits<double>::Max());
};
