// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include <atomic>

class UAudioComponent;
class USoundWaveProcedural;

/**
 * Rain, wind and thunder, synthesised so that the project needs no sound files.
 * Update runs on the game thread; the samples are made on the audio thread.
 */
class FAeroStormAudio : public TSharedFromThis<FAeroStormAudio, ESPMode::ThreadSafe>
{
public:
	/** Returns the playing component, which the caller must keep; null without an audio device. */
	UAudioComponent* Start(AActor& Owner);
	void Update(float RainMmPerHour, float WindMps);
	/** Thunder is heard after the flash, by the time sound needs for the distance. */
	void Thunder(float DistanceM);

private:
	void Fill(USoundWaveProcedural* Wave, int32 Samples);

	std::atomic<float> Rain{0.0f}, Wind{0.0f};
	std::atomic<float> ClapDelay{-1.0f}, ClapLoudness{0.0f};
	// Audio thread only.
	uint32 Noise = 0x2545F491u;
	float SmoothRain = 0.0f, SmoothWind = 0.0f, LowRain = 0.0f, LowWind = 0.0f, LowWind2 = 0.0f, Gust = 0.0f, LowThunder = 0.0f, LowThunder2 = 0.0f;
	float ClapIn = -1.0f, ClapAge = 100.0f, ClapVolume = 0.0f;
};
