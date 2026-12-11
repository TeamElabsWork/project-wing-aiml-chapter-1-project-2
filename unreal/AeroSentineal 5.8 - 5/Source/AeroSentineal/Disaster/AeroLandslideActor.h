// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "AeroLandslideActor.generated.h"

class UStaticMeshComponent;
class UNiagaraComponent;

/**
 * Slope failure.
 *
 * The one hazard whose truth moves. The debris mass travels downslope as severity rises, so the
 * footprint centre is the debris front rather than the trigger point - a drone surveying the original
 * scar would otherwise be told there was nothing there, which is exactly the failure mode a static
 * decoration has.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroLandslideActor : public AAeroDisasterActor
{
	GENERATED_BODY()

public:
	AAeroLandslideActor();

	/** Downslope direction in world space. Normalised on use. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	FVector SlideDirection = FVector(-1.0f, 0.0f, 0.0f);

	/**
	 * Cap on how far the debris front may travel, cm.
	 *
	 * The actual run-out is set by the drop the slope allows; this only bounds it, and is also the answer
	 * when there is no landscape to fail onto.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	float SlideDistanceCm = 6000.0f;

	/**
	 * Angle of reach: the gradient from the crest of the failure to the toe of the debris, degrees.
	 *
	 * Run-out is not a free parameter. A mass that drops H metres down a slope stops roughly H / tan(angle)
	 * out, because that is where the energy budget of the descent is spent on friction and internal
	 * collision. 30 degrees is a typical debris-flow value; 45 would be a rock fall that stops short.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide", meta = (ClampMin = "5.0", ClampMax = "60.0"))
	float TravelAngleDeg = 30.0f;

	/** How far downslope the terrain is probed for the toe of the failure, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	float RunoutProbeCm = 12000.0f;

	/** Depth of the debris pile, cm. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	float DebrisHeightCm = 400.0f;

	/** Dust raised at the centre at full severity, ug/m3 of PM2.5. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	float PeakPm25DeltaUgPerM3 = 400.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Landslide")
	float PeakVisibilityLossFraction = 0.5f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Disaster|Landslide")
	TObjectPtr<UStaticMeshComponent> DebrisMass;

	/** Tumbling rock and dust kicked up along the slide. Driven by "Severity", scaled to the footprint. */
	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Disaster|Landslide")
	TObjectPtr<UNiagaraComponent> DebrisFX;

	/** Last severity pushed to the debris system, so an unchanged frame does not re-set it. */
	float DebrisFXSeverity = -1.0f;

	/** World position the debris front has reached, cm. */
	UFUNCTION(BlueprintPure, Category = "Aero|Disaster|Landslide")
	FVector GetDebrisFrontLocation() const;

	/**
	 * Run-out the slope allows, cm: the drop from the crest to the terrain low point, over tan(TravelAngleDeg).
	 *
	 * Cached because it depends only on terrain and the crest, neither of which the simulation moves, and
	 * because GetFootprintCentre is called from every ground-truth query.
	 */
	float ComputeRunoutDistanceCm() const;

	virtual FVector GetFootprintCentre() const override;
	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;

protected:
	virtual void ApplyDisasterState() override;

private:
	/** -1 until the first probe. */
	mutable float CachedRunoutCm = -1.0f;
};
