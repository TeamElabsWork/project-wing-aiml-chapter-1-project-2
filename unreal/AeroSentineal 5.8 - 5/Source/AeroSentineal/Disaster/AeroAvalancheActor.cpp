// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroAvalancheActor.h"

AAeroAvalancheActor::AAeroAvalancheActor()
{
	DisasterType = EAeroDisasterType::Avalanche;
	TriggerDurationSimSeconds = 3.0f;
	DevelopDurationSimSeconds = 28.0f;
	PeakDurationSimSeconds = 150.0f;
	RecedeDurationSimSeconds = 260.0f;
	SlideDistanceCm = 9000.0f;
	TravelAngleDeg = 23.0f;		// snow runs out further than earth
	DebrisHeightCm = 320.0f;
	PeakPm25DeltaUgPerM3 = 15.0f;	// ice crystals, hardly any fine dust
	PeakVisibilityLossFraction = 0.7f;

	SheetMaterial = TEXT("M_AeroHazardSnow");
	SheetColour = FLinearColor(0.58f, 0.62f, 0.70f, 1.0f);
	RockColour = FLinearColor(0.62f, 0.66f, 0.73f);
	CloudFrom = FLinearColor(0.80f, 0.82f, 0.86f);
	CloudTo = FLinearColor(0.88f, 0.90f, 0.93f);
	CloudSizeCm = 1900.0f;
	CloudOpacity = 0.8f;
	RockCount = 130;
}

float AAeroAvalancheActor::GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const
{
	return GetGroundTruthAtLocation(WorldLocation).DisasterType == EAeroDisasterType::Avalanche ? -6.0f : 0.0f;
}
