// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "UObject/SoftObjectPath.h"
#include "Core/AeroTypes.h"
#include "AeroWeatherDirector.generated.h"

class ADirectionalLight;
class ASkyLight;
class AExponentialHeightFog;
class UNiagaraComponent;
class UProceduralMeshComponent;
class UDecalComponent;
class UAudioComponent;
class UMaterialParameterCollection;
class FAeroStormAudio;
class UMaterialInstanceDynamic;

/** One named weather preset and the atmosphere it produces. */
USTRUCT(BlueprintType)
struct FAeroWeatherPresetEntry
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	EAeroWeatherPreset Preset = EAeroWeatherPreset::Clear;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	FAeroWeatherState State;
};

/**
 * Drives the level's atmosphere from a small set of editable weather presets and blends between
 * them over sim time, so weather is a gradual environmental process rather than a hard switch.
 *
 * The director owns no data of its own beyond the current state: disasters (Phase 4) call
 * SetWeatherPreset, and sensors (Phase 5) read GetWeatherState as ground truth. That keeps weather
 * between the two without either depending on the other.
 */
UCLASS(Blueprintable)
class AEROSENTINEAL_API AAeroWeatherDirector : public AActor
{
	GENERATED_BODY()

public:
	AAeroWeatherDirector();

	/** Editable preset table. Defaults are built in the constructor. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	TArray<FAeroWeatherPresetEntry> Presets;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	EAeroWeatherPreset InitialPreset = EAeroWeatherPreset::Clear;

	/** Blend length used when a caller does not specify one. 0 snaps immediately. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	float DefaultBlendSeconds = 20.0f;

	/** Cycle through the presets on a timer. Useful for unattended demos. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	bool bAutoCycle = false;

	/** Sim seconds between automatic preset changes. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	float AutoCycleIntervalSeconds = 1800.0f;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	TObjectPtr<ADirectionalLight> SunLight;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	TObjectPtr<ASkyLight> SkyLight;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Weather")
	TObjectPtr<AExponentialHeightFog> HeightFog;

	// --- Visual weather -------------------------------------------------------
	// Cloud coverage and precipitation are ground truth that sensors read; these
	// systems are what make that ground truth visible on screen.

	/** Low drifting ground mist. Drives "Intensity" from fog density. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	FSoftObjectPath FogMistSystemPath = FSoftObjectPath(TEXT("/Game/AeroSentinel/VFX/NS_AeroFogMist.NS_AeroFogMist"));

	/** Overhead cloud ceiling. Drives "Coverage" from cloud coverage. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	FSoftObjectPath CloudDeckSystemPath = FSoftObjectPath(TEXT("/Game/AeroSentinel/VFX/NS_AeroCloudDeck.NS_AeroCloudDeck"));

	/** The visible lightning bolt. Bursts once per strike; the lights carry the flash itself. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	FSoftObjectPath LightningBoltSystemPath = FSoftObjectPath(TEXT("/Game/AeroSentinel/VFX/NS_AeroLightningBolt.NS_AeroLightningBolt"));

	/** How far from the viewer a bolt may land, cm. Keeps strikes in shot without landing on the camera. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningBoltMinDistanceCm = 20000.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningBoltMaxDistanceCm = 60000.0f;

	/** Air temperature (C) at or below which precipitation falls as snow instead of rain. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float PrecipitationFreezesBelowC = 1.0f;

	/** Brief sun spike brought in by a lightning strike, added on top of the preset's intensity. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningSunBoost = 35.0f;

	/** Brief sky-light spike brought in by a lightning strike. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningSkyBoost = 14.0f;

	/** Seconds a single flash takes to decay from full to nothing. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningFlashSeconds = 0.35f;

	/** Precipitation (mm/h) below which no lightning is produced at all. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Aero|Weather|VFX")
	float LightningMinPrecipitation = 10.0f;

	/** Create and start the visual weather systems. Called on BeginPlay; callable again if needed. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Weather|VFX")
	void BindWeatherFX();

	/** Blend to a preset over BlendSeconds (negative = DefaultBlendSeconds). */
	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetWeatherPreset(EAeroWeatherPreset NewPreset, float BlendSeconds = -1.0f);

	/**
	 * Hand the atmosphere to the individual setters below instead of to a preset.
	 *
	 * Entering manual mode freezes the blend where it currently stands, so switching over mid-storm
	 * keeps the sky already on screen instead of snapping to the last target preset. Choosing a
	 * preset releases manual mode again.
	 */
	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetManualWeatherActive(bool bActive);

	/** Take the weather, the time of day and lightning from the running world plan. A preset or a manual setting ends it. */
	void FollowLivingWorld();
	/** Back to the level's own weather and time of day. */
	void StopFollowingLivingWorld();
	bool IsFollowingLivingWorld() const { return bFollowLivingWorld && !bManualWeatherActive; }

	/** Where the wind blows to, radians from world X towards Y. */
	double GetWindHeading() const { return WindHeading; }
	/** Light falling on open ground, on the scale of the sun and sky intensities. */
	float GetGroundLight() const;
	/** Horizontal wind, cm/s. */
	FVector GetWindVelocity() const;

	UFUNCTION(BlueprintPure, Category = "Aero|Weather")
	bool IsManualWeatherActive() const { return bManualWeatherActive; }

	// Individual parameter control. Each writes through to the bound lights and fog immediately.

	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetWindSpeedMps(float NewValue);

	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetAirTemperatureC(float NewValue);

	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetPrecipitationMmPerHour(float NewValue);

	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetVisibilityMeters(float NewValue);

	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void SetCloudCoverage(float NewValue);

	/** Push CurrentState onto the bound lights and fog. Called automatically while blending. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void ApplyCurrentState();

	/** Find the level's sun, sky light and height fog. Called on BeginPlay; callable again if they change. */
	UFUNCTION(BlueprintCallable, Category = "Aero|Weather")
	void BindAtmosphereActors();

	UFUNCTION(BlueprintPure, Category = "Aero|Weather")
	FAeroWeatherState GetWeatherState() const { return CurrentState; }

	UFUNCTION(BlueprintPure, Category = "Aero|Weather")
	EAeroWeatherPreset GetCurrentPreset() const { return CurrentPreset; }

	UFUNCTION(BlueprintPure, Category = "Aero|Weather")
	EAeroWeatherPreset GetTargetPreset() const { return TargetPreset; }

	/** True while a preset blend is in progress. */
	UFUNCTION(BlueprintPure, Category = "Aero|Weather")
	bool IsBlending() const { return BlendDuration > KINDA_SMALL_NUMBER && BlendElapsed < BlendDuration; }

	virtual void Tick(float DeltaSeconds) override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	void AdvanceWeather(float DeltaSeconds);

private:
	/** Bind the atmosphere actors if needed, then push the state out with the blend frozen. */
	void ApplyManualChange();

	/** Keep the systems on the viewer and push the current state into their parameters. */
	void UpdateWeatherFX(float DeltaSeconds);
	void UpdateRainImpacts(const FVector& Anchor, float RainAmount);

	/** Advance the storm flash envelope; strikes are scheduled while precipitation is heavy enough. */
	void UpdateLightning(float DeltaSeconds);

	/** Burst the visible bolt near the viewer, on the same frame the lights flash. */
	void SpawnLightningBolt(const FVector* Ground = nullptr);

	/** Weather, sun and ground from the world plan at the current instant. */
	void AdvanceLivingWorld();
	/** Place the sun for an hour of the day. */
	void SetSunHour(double Hour);
	/** Tell the ground and plant materials how wet and how snowy they are. */
	void PushSurface(float Wetness, float Snow);

	/** Where the weather effects should sit: the viewer, falling back to the director itself. */
	FVector ResolveFXAnchor() const;

	/** Raindrops or snowflakes. The material keeps them in a box around whichever camera is looking. */
	UPROPERTY(Transient)
	TObjectPtr<UProceduralMeshComponent> Falling;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> FallingMaterial;

	/** How far everything has fallen so far, kept within one box. */
	FVector FallenCm = FVector::ZeroVector;
	void UpdateFalling(float DeltaSeconds, const FVector& Anchor, float Rain, float Snow);

	UPROPERTY(Transient)
	TObjectPtr<UNiagaraComponent> FogMistFX;

	UPROPERTY(Transient)
	TObjectPtr<UNiagaraComponent> CloudDeckFX;

	UPROPERTY()
	TObjectPtr<UDecalComponent> RainImpacts;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> RainImpactMaterial;

	double NextImpactProbe = 0.0;
	float ImpactAmount = -1.0f;

	/** Last values pushed to the systems, so an unchanged frame does not re-set them. */
	float MistFXIntensity = -1.0f;
	float CloudFXCoverage = -1.0f;

	/** 1.0 at the instant of a strike, decaying to 0. Added to the sun and sky intensities. */
	float LightningFlash = 0.0f;

	/** Sim time of the next scheduled strike. */
	double NextLightningSeconds = 0.0;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialParameterCollection> SurfaceParameters;

	UPROPERTY(Transient)
	TObjectPtr<UAudioComponent> AmbienceComponent;
	TSharedPtr<FAeroStormAudio, ESPMode::ThreadSafe> Ambience;

	bool bFollowLivingWorld = false;
	double WindHeading = 0.0;
	/** Strikes of the plan already shown, and how much of full daylight there is. */
	int32 StrikesShown = 0;
	FVector LastFXAnchor = FVector::ZeroVector;
	FRotator AuthoredSun = FRotator::ZeroRotator;
	double StrikePlanStart = -1.0;
	float Daylight = 1.0f;
	float PushedWetness = -1.0f;
	float PushedSnow = -1.0f;

	/** True while the individual setters own the atmosphere and preset blending is suspended. */
	bool bManualWeatherActive = false;

	void BuildDefaultPresets();
	bool FindPreset(EAeroWeatherPreset Preset, FAeroWeatherState& OutState) const;
	void AdvanceAutoCycle();

	FAeroWeatherState CurrentState;
	FAeroWeatherState BlendFromState;
	FAeroWeatherState BlendToState;

	EAeroWeatherPreset CurrentPreset = EAeroWeatherPreset::Clear;
	EAeroWeatherPreset TargetPreset = EAeroWeatherPreset::Clear;

	float BlendElapsed = 0.0f;
	float BlendDuration = 0.0f;
	double LastCycleSeconds = 0.0;
};
