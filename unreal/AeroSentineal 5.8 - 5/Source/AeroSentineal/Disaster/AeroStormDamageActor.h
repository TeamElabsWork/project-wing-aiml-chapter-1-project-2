// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroDisasterActor.h"
#include "Disaster/AeroHazardVisuals.h"
#include "AeroStormDamageActor.generated.h"

/** Downburst of a thunderstorm: air crashes down, races outward and lays the trees flat, away from its centre. */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroStormDamageActor : public AAeroDisasterActor
{
	GENERATED_BODY()

public:
	AAeroStormDamageActor();

	/** Dust and leaves in the air at the centre at full severity, ug/m3 of PM2.5. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Storm")
	float PeakPm25DeltaUgPerM3 = 90.0f;

	/** Rain-cooled air that comes down with the burst, Celsius. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Disaster|Storm")
	float PeakCoolingCelsius = 6.0f;

	virtual FAeroEnvironmentalDelta GetEnvironmentalDeltaAt(const FVector& WorldLocation) const override;

protected:
	virtual void DrawHazard() override;
	virtual void ChangeWorld(bool bActive) override;
	virtual float ComputeAffectedRadiusCm(float InSeverity) const override;

private:
	FAeroTakenTrees Trees;
	TArray<FVector> Litter;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Debris;
	UPROPERTY(Transient)
	TObjectPtr<class UInstancedStaticMeshComponent> Blast;
};
