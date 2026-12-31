// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Disaster/AeroLandslideActor.h"
#include "AeroAvalancheActor.generated.h"

/** Snow avalanche: a slide that runs faster and further than earth, under a tall cloud of powder. */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroAvalancheActor : public AAeroLandslideActor
{
	GENERATED_BODY()

public:
	AAeroAvalancheActor();
	virtual float GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const override;
};
