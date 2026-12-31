// Copyright AeroSentinel. All Rights Reserved.

#include "World/AeroStormAudio.h"

#include "Components/AudioComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Sound/SoundWaveProcedural.h"

namespace
{
	constexpr int32 SampleRate = 22050;
}

UAudioComponent* FAeroStormAudio::Start(AActor& Owner)
{
	if (!FApp::CanEverRenderAudio() || !Owner.GetWorld()->GetAudioDeviceRaw()) return nullptr;
	USoundWaveProcedural* Wave = NewObject<USoundWaveProcedural>(&Owner);
	Wave->SetSampleRate(SampleRate);
	Wave->NumChannels = 1;
	Wave->Duration = INDEFINITELY_LOOPING_DURATION;
	Wave->SoundGroup = SOUNDGROUP_Default;
	Wave->bLooping = false;
	Wave->OnSoundWaveProceduralUnderflow = FOnSoundWaveProceduralUnderflow::CreateSP(this, &FAeroStormAudio::Fill);
	UAudioComponent* Component = NewObject<UAudioComponent>(&Owner);
	Component->bAutoActivate = false;
	Component->bAllowSpatialization = false;
	Component->SetSound(Wave);
	Component->RegisterComponent();
	Component->Play();
	return Component;
}

void FAeroStormAudio::Update(float RainMmPerHour, float WindMps)
{
	Rain = FMath::Clamp(FMath::Sqrt(FMath::Max(RainMmPerHour, 0.0f) / 30.0f), 0.0f, 1.0f);
	Wind = FMath::Clamp(WindMps / 12.0f, 0.0f, 1.0f);
}

void FAeroStormAudio::Thunder(float DistanceM)
{
	ClapLoudness = FMath::Clamp(180.0f / FMath::Max(DistanceM, 60.0f), 0.08f, 1.0f);
	ClapDelay = DistanceM / 343.0f;
}

void FAeroStormAudio::Fill(USoundWaveProcedural* Wave, int32 Samples)
{
	Samples = FMath::Clamp(Samples, 1024, 8192);
	TArray<int16> Out;
	Out.SetNumUninitialized(Samples);
	const float NewClap = ClapDelay.exchange(-1.0f);
	if (NewClap >= 0.0f) { ClapIn = NewClap; }
	for (int16& Sample : Out)
	{
		Noise ^= Noise << 13; Noise ^= Noise >> 17; Noise ^= Noise << 5;
		const float White = static_cast<int32>(Noise) / 2147483648.0f;
		SmoothRain += (Rain - SmoothRain) * 0.0002f;
		SmoothWind += (Wind - SmoothWind) * 0.0001f;
		LowRain += (White - LowRain) * 0.35f;
		LowWind += (White - LowWind) * 0.02f;
		LowWind2 += (LowWind - LowWind2) * 0.02f;
		Gust += (White - Gust) * 0.00008f;
		if (ClapIn >= 0.0f && (ClapIn -= 1.0f / SampleRate) < 0.0f) { ClapAge = 0.0f; ClapVolume = ClapLoudness; }
		ClapAge += 1.0f / SampleRate;
		LowThunder += (White - LowThunder) * 0.012f;
		LowThunder2 += (LowThunder - LowThunder2) * 0.03f;
		// A crack when close by, then a rolling rumble.
		const float Crack = ClapVolume * ClapVolume * FMath::Exp(-ClapAge * 14.0f) * LowRain;
		const float Rumble = FMath::Min(ClapAge * 6.0f, 1.0f) * FMath::Exp(-ClapAge * 0.9f) * (0.65f + 0.35f * FMath::Sin(ClapAge * 9.0f)) * LowThunder2 * 14.0f;
		const float Value = 0.16f * SmoothRain * (White - LowRain * 0.6f)
			+ SmoothWind * SmoothWind * LowWind2 * 5.0f * (1.0f + FMath::Clamp(Gust * 120.0f, -0.6f, 0.6f))
			+ ClapVolume * Rumble + 0.7f * Crack;
		Sample = static_cast<int16>(FMath::Clamp(Value, -1.0f, 1.0f) * 30000.0f);
	}
	Wave->QueueAudio(reinterpret_cast<const uint8*>(Out.GetData()), Out.Num() * sizeof(int16));
}
