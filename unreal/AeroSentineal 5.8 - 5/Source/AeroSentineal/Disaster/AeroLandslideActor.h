// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "Disaster/AeroHazardVisuals.h"
#include "AeroLandslideActor.generated.h"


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
	virtual FAeroGroundTruth GetGroundTruthAtLocation(const FVector& WorldLocation) const override;
	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;

protected:
	virtual void DrawHazard() override;
	virtual void ChangeWorld(bool bActive) override;
	virtual float ComputeAffectedRadiusCm(float InSeverity) const override;

	/** What slides: earth and rock here, snow in an avalanche. */
	const TCHAR* SheetMaterial = TEXT("M_AeroHazardEarth");
	FLinearColor SheetColour = FLinearColor(0.175f, 0.105f, 0.060f, 1.0f);
	FLinearColor RockColour = FLinearColor(0.21f, 0.17f, 0.135f);
	FLinearColor CloudFrom = FLinearColor(0.16f, 0.115f, 0.075f), CloudTo = FLinearColor(0.24f, 0.20f, 0.16f);
	float CloudSizeCm = 1700.0f, CloudOpacity = 0.38f;
	int32 RockCount = 170;

private:
	/** Heights of the ground along and across the track, so moving debris follows it. */
	void SurveyTrack() const;
	FVector TrackPoint(double Along, double Across) const;
	/** Half the width of the track at a distance from the crest: a narrow scar that fans out at the toe. */
	double TrackHalfWidth(double Along) const;
	/** Depth of the material at a point of the track, negative where there is none. */
	double SheetDepth(double Along, double Across) const;
	/** Distance the front has come, cm. */
	double GetFrontCm() const;
	bool GetTrackPosition(const FVector& WorldLocation, double& Along, double& Across) const;
	static constexpr int32 TrackRows = 57;
	static constexpr int32 TrackColumns = 11;
	mutable TArray<float> TrackZ;
	mutable double TrackLength = 0.0;
	FAeroTakenTrees Trees;
	UPROPERTY(Transient)
	TObjectPtr<class UProceduralMeshComponent> Sheet;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Rocks;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Cloud;

	/** -1 until the first probe. */
	mutable float CachedRunoutCm = -1.0f;
};
