// Copyright AeroSentinel. All Rights Reserved.

#include "Sensors/AeroThermalCameraComponent.h"

#include "Components/SceneCaptureComponent2D.h"
#include "Core/AeroLog.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "IImageWrapperModule.h"
#include "ImageWriteTask.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Sensors/AeroRecordWriter.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroWeatherDirector.h"

namespace
{
	/**
	 * Deterministic per-pixel noise in [-1, 1].
	 *
	 * A Box-Muller draw for each of ~77k pixels would cost more than the frame it perturbs, and per-pixel
	 * sensor noise does not need a gaussian to read correctly. Keyed on the pixel and the instant, so a
	 * replayed run reproduces the same frame bit for bit.
	 */
	float AeroThermalPixelNoise(int32 X, int32 Y, double SimulationSeconds)
	{
		uint32 Seed = HashCombine(GetTypeHash(X), GetTypeHash(Y));
		Seed = HashCombine(Seed, GetTypeHash(FMath::RoundToInt64(SimulationSeconds * 100.0)));
		Seed = HashCombine(Seed, 0x9E3779B9u);
		return static_cast<float>(static_cast<double>(Seed) / 4294967295.0 * 2.0 - 1.0);
	}
}

UAeroThermalCameraComponent::UAeroThermalCameraComponent()
{
	SensorName = TEXT("Thermal");

	// Same cadence as the RGB channel so a thermal frame and an RGB frame of the same instant pair up.
	CaptureIntervalSimSeconds = 5.0f;

	ResolutionX = 320;
	ResolutionY = 240;
}

void UAeroThermalCameraComponent::CaptureSample(double SimulationSeconds)
{
	// Built BEFORE the base class captures: AddSensorFields runs inside it and copies this frame's
	// statistics into the record, and the radiometric file must carry the same base name as the frame
	// it belongs to (the sample index only advances at the end of the base capture).
	BuildRadiometricFrame(SimulationSeconds);

	Super::CaptureSample(SimulationSeconds);
}

void UAeroThermalCameraComponent::BuildRadiometricFrame(double SimulationSeconds)
{
	LastRadiometricFile.Reset();
	LastRadiometricStatus.Reset();
	LastTemperatures.Reset();

	UWorld* World = GetWorld();
	if (!World || ResolutionX <= 0 || ResolutionY <= 0)
	{
		LastRadiometricStatus = TEXT("no_world");
		return;
	}

	const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>();
	if (!Disasters)
	{
		LastRadiometricStatus = TEXT("no_disaster_subsystem");
		return;
	}

	float AmbientC = 20.0f;
	if (const AAeroWeatherDirector* Weather = Cast<AAeroWeatherDirector>(
			UGameplayStatics::GetActorOfClass(World, AAeroWeatherDirector::StaticClass())))
	{
		AmbientC = Weather->GetWeatherState().AirTemperatureC;
	}

	const FTransform CameraTransform = SceneCapture ? SceneCapture->GetComponentTransform() : GetComponentTransform();
	const FVector CameraPosition = CameraTransform.GetLocation();
	const FQuat CameraRotation = CameraTransform.GetRotation();

	// Flat-ground stand-in: the ray model uses the terrain height under the airframe as the plane every
	// downward pixel meets. Relief across the view is not resolved, and the record says so.
	float GroundZ = static_cast<float>(CameraPosition.Z) - 3000.0f;
	{
		FHitResult Hit;
		if (AAeroHighlandLandscape::TraceTerrain(*World, CameraPosition, Hit))
		{
			GroundZ = static_cast<float>(Hit.ImpactPoint.Z);
		}
	}
	const double HeightAboveGround = FMath::Max(CameraPosition.Z - static_cast<double>(GroundZ), 1.0);

	const double TanHalfHorizontal = FMath::Tan(
		FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(FOVAngle), 5.0, 175.0) * 0.5));
	const double Focal = (ResolutionX * 0.5) / TanHalfHorizontal;

	const int32 PixelCount = ResolutionX * ResolutionY;
	LastTemperatures.SetNumUninitialized(PixelCount);

	double Sum = 0.0;
	float MinC = TNumericLimits<float>::Max();
	float MaxC = -TNumericLimits<float>::Max();

	for (int32 Y = 0; Y < ResolutionY; ++Y)
	{
		for (int32 X = 0; X < ResolutionX; ++X)
		{
			// Camera space: +X along the optical axis, +Y right, +Z up; image rows grow downward.
			const FVector DirectionCamera(1.0,
				(X + 0.5 - ResolutionX * 0.5) / Focal,
				-(Y + 0.5 - ResolutionY * 0.5) / Focal);
			const FVector DirectionWorld = CameraRotation.RotateVector(DirectionCamera.GetSafeNormal());

			float TemperatureC = AmbientC;
			if (DirectionWorld.Z < -0.02)
			{
				const double Distance = HeightAboveGround / -DirectionWorld.Z;
				if (Distance < MaxGroundRangeCm)
				{
					const FVector GroundPoint = CameraPosition + DirectionWorld * Distance;
					float SurfaceDeltaC = 0.0f;
					Disasters->GetSurfaceTemperatureDeltaCAt(GroundPoint, SurfaceDeltaC);
					TemperatureC += SurfaceDeltaC;
				}
			}
			else
			{
				// The ray never meets the ground: open sky.
				TemperatureC = AmbientC - SkyDepressionCelsius;
			}

			if (PixelNoiseSigmaCelsius > 0.0f)
			{
				TemperatureC += PixelNoiseSigmaCelsius * AeroThermalPixelNoise(X, Y, SimulationSeconds);
			}

			LastTemperatures[Y * ResolutionX + X] = TemperatureC;
			Sum += TemperatureC;
			MinC = FMath::Min(MinC, TemperatureC);
			MaxC = FMath::Max(MaxC, TemperatureC);
		}
	}

	LastFrameMinC = MinC;
	LastFrameMaxC = MaxC;
	LastFrameMeanC = static_cast<float>(Sum / FMath::Max(PixelCount, 1));

	if (!bWriteRadiometric || !bWriteFramesToDisk)
	{
		// The field is still built above: the record's frame statistics and the palette image need it.
		LastRadiometricStatus = TEXT("disabled");
		return;
	}

	// 16-bit, 0.01 C resolution from -40 C: the temperatures themselves, not a palette.
	TArray<uint16> Raw;
	Raw.SetNumUninitialized(PixelCount);
	for (int32 Index = 0; Index < PixelCount; ++Index)
	{
		Raw[Index] = static_cast<uint16>(FMath::Clamp(
			FMath::RoundToInt((LastTemperatures[Index] + 40.0f) * 100.0f), 0, 65535));
	}

	IImageWrapperModule& Module = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
	const TSharedPtr<IImageWrapper> Wrapper = Module.CreateImageWrapper(EImageFormat::PNG);
	if (!Wrapper.IsValid()
		|| !Wrapper->SetRaw(Raw.GetData(), Raw.Num() * sizeof(uint16), ResolutionX, ResolutionY, ERGBFormat::Gray, 16))
	{
		LastRadiometricStatus = TEXT("encode_unsupported");
		UE_LOG(LogAeroSentinel, Warning,
			TEXT("Thermal camera %s could not encode a 16-bit radiometric PNG; the frame keeps its palette only"),
			*GetName());
		return;
	}

	const FString Directory = AeroRecord::BuildSensorDirectory(this);
	const FString FileName = AeroRecord::BuildBaseFileName(this) + TEXT("_radiometric.png");
	const FString Path = FPaths::Combine(Directory, FileName);
	IFileManager::Get().MakeDirectory(*Directory, true);

	if (FFileHelper::SaveArrayToFile(Wrapper->GetCompressed(), *Path))
	{
		LastRadiometricFile = FileName;
		LastRadiometricStatus = TEXT("written");
	}
	else
	{
		LastRadiometricStatus = TEXT("write_failed");
		UE_LOG(LogAeroSentinel, Warning, TEXT("Thermal camera %s could not write %s"), *GetName(), *Path);
	}
}

void UAeroThermalCameraComponent::ConfigureFrame(FImageWriteTask& Image) const
{
	if (LastTemperatures.Num() != ResolutionX * ResolutionY)
	{
		// No field for this frame (no world to ask): fall back to the captured render rather than writing
		// a blank picture.
		Super::ConfigureFrame(Image);
		return;
	}

	float DisplayMin = FixedDisplayMinCelsius;
	float DisplayMax = FixedDisplayMaxCelsius;
	if (bAutoGain)
	{
		DisplayMin = LastFrameMinC;
		// A floor on the span keeps per-pixel noise from being stretched into a rainbow on a flat scene.
		DisplayMax = FMath::Max(LastFrameMaxC, LastFrameMinC + 10.0f);
	}
	const float Span = FMath::Max(DisplayMax - DisplayMin, 1.0e-3f);

	TArray<float> Temperatures = LastTemperatures;
	Image.PixelPreProcessors.Add([Cold = ColdColor, Mid = MidColor, Hot = HotColor,
		Temperatures = MoveTemp(Temperatures), DisplayMin, Span](FImagePixelData* PixelData)
	{
		auto& Pixels = static_cast<TImagePixelData<FColor>*>(PixelData)->Pixels;
		const int64 Count = FMath::Min<int64>(Pixels.Num(), static_cast<int64>(Temperatures.Num()));
		for (int64 Index = 0; Index < Count; ++Index)
		{
			const float Luma = FMath::Clamp((Temperatures[Index] - DisplayMin) / Span, 0.0f, 1.0f);
			const FLinearColor Color = Luma < 0.5f ? FMath::Lerp(Cold, Mid, Luma * 2.0f)
				: FMath::Lerp(Mid, Hot, (Luma - 0.5f) * 2.0f);
			Pixels[Index] = Color.ToFColor(true);
		}
	});

	// ToFColor(true) already encodes display-referred sRGB, so the encoded bytes must be tagged as such.
	Image.PixelPreProcessors.Add([](FImagePixelData* Pixels) { Pixels->SetSRGB(true); });
	Image.AddPreProcessorToSetAlphaOpaque();
}

void UAeroThermalCameraComponent::AddSensorFields(TSharedRef<FJsonObject> Root, double SimulationSeconds) const
{
	// Ground truth: the atmosphere the airframe is actually flying through.
	float GroundTruthCelsius = -1000.0f;
	if (const UWorld* World = GetWorld())
	{
		if (const AAeroWeatherDirector* Weather = Cast<AAeroWeatherDirector>(
				UGameplayStatics::GetActorOfClass(World, AAeroWeatherDirector::StaticClass())))
		{
			GroundTruthCelsius = Weather->GetWeatherState().AirTemperatureC;
		}
	}

	// The shared deterministic draw keeps this channel's noise consistent with the others.
	const float Gaussian = AeroRecord::GaussianSample(this, SimulationSeconds, 5);
	const bool bDropped = AeroRecord::DeterministicFraction(this, SimulationSeconds, 95) < DropoutProbability;
	const float MeasuredCelsius = GroundTruthCelsius + SensorBiasCelsius + Gaussian * SensorNoiseSigmaCelsius;

	TSharedRef<FJsonObject> Thermal = MakeShared<FJsonObject>();
	Thermal->SetNumberField(TEXT("ambient_air_c_ground_truth"), GroundTruthCelsius);
	Thermal->SetBoolField(TEXT("dropout"), bDropped);
	if (!bDropped)
	{
		Thermal->SetNumberField(TEXT("ambient_air_c_measured"), MeasuredCelsius);
	}
	Thermal->SetNumberField(TEXT("sensor_bias_c"), SensorBiasCelsius);
	Thermal->SetNumberField(TEXT("sensor_sigma_c"), SensorNoiseSigmaCelsius);
	Thermal->SetNumberField(TEXT("dropout_probability"), DropoutProbability);
	Thermal->SetStringField(TEXT("image_kind"), TEXT("false_colour_from_radiometric_field"));
	Thermal->SetStringField(TEXT("scene_model"), TEXT("ambient + hazard_surface_field; flat_ground_ray"));
	Thermal->SetBoolField(TEXT("auto_gain"), bAutoGain);
	Thermal->SetNumberField(TEXT("frame_min_c"), LastFrameMinC);
	Thermal->SetNumberField(TEXT("frame_max_c"), LastFrameMaxC);
	Thermal->SetNumberField(TEXT("frame_mean_c"), LastFrameMeanC);
	Thermal->SetStringField(TEXT("radiometric_status"), LastRadiometricStatus);
	if (!LastRadiometricFile.IsEmpty())
	{
		Thermal->SetStringField(TEXT("radiometric_file"), LastRadiometricFile);
		Thermal->SetStringField(TEXT("radiometric_encoding"), TEXT("uint16_png: temperature_c = raw / 100 - 40"));
	}
	Root->SetObjectField(TEXT("thermal"), Thermal);
	SetLastMeasurement(Thermal);

	if (!bDropped)
	{
		LastMeasuredAmbientC = MeasuredCelsius;
	}
}
