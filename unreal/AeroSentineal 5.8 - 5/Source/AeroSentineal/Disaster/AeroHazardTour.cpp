// Copyright AeroSentinel. All Rights Reserved.

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Disaster/AeroDisasterActor.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Disaster/AeroHazardVisuals.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "HAL/IConsoleManager.h"
#include "Kismet/GameplayStatics.h"
#include "TimerManager.h"
#include "UnrealClient.h"
#include "World/AeroLivingWorldSubsystem.h"
#include "World/AeroWeatherDirector.h"

namespace
{
	struct FStop { const TCHAR* Name; EAeroDisasterType Type; EAeroWeatherPreset Weather; float Seconds, Distance; };

	/** Show one hazard, some seconds after it began, in weather that suits it. */
	void Look(UWorld& World, const FStop& Stop, float Seconds)
	{
		auto* Living = World.GetSubsystem<UAeroLivingWorldSubsystem>();
		auto* Disasters = World.GetSubsystem<UAeroDisasterSubsystem>();
		APlayerController* Player = UGameplayStatics::GetPlayerController(&World, 0);
		if (!Living || !Disasters || !Player) return;
		const FAeroTerrainSurvey& Survey = Living->GetSurvey();
		Disasters->StopScenario();
		const FAeroTerrainCell* Best = nullptr;
		double BestScore = 0.0;
		for (const FAeroTerrainCell& Cell : Survey.Cells)
		{
			const double Score = AeroSuitability(Stop.Type, Cell) * (FVector::Dist2D(Cell.Ground, Survey.Centre) < 45000.0 ? 1.0 : 0.0);
			if (Score > BestScore) { BestScore = Score; Best = &Cell; }
		}
		if (!Best) return;
		AAeroDisasterActor* Hazard = Disasters->ShowHazard(Stop.Type, Best->Ground, Seconds);
		if (!Hazard) return;
		for (TActorIterator<AAeroWeatherDirector> Director(&World); Director; ++Director) Director->SetWeatherPreset(Stop.Weather, 0.0f);

		// From the side the ground falls away to, looking back at it.
		FVector Side(1, 0, 0);
		double Lowest = MAX_dbl;
		const FVector Middle = Hazard->GetFootprintCentre();
		for (int32 Step = 0; Step < 16; ++Step)
		{
			const FVector Way(FMath::Cos(Step * UE_PI / 8), FMath::Sin(Step * UE_PI / 8), 0.0);
			const double Z = FMath::Max(AeroHazard::OnGround(World, Middle + Way * Stop.Distance * 0.5).Z, AeroHazard::OnGround(World, Middle + Way * Stop.Distance).Z);
			if (Z < Lowest) { Lowest = Z; Side = Way; }
		}
		FVector Eye = Middle + Side * Stop.Distance;
		Eye.Z = FMath::Max(Lowest + 2500.0, Middle.Z + Stop.Distance * 0.38);
		FActorSpawnParameters Params;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		static TWeakObjectPtr<ACameraActor> Camera;
		if (!Camera.IsValid() || Camera->GetWorld() != &World) Camera = World.SpawnActor<ACameraActor>(Eye, FRotator::ZeroRotator, Params);
		if (!Camera.IsValid()) return;
		Camera->SetActorLocationAndRotation(Eye, (Middle + FVector(0, 0, 400) - Eye).Rotation());
		Camera->GetCameraComponent()->bConstrainAspectRatio = false;
		Player->SetViewTarget(Camera.Get());
	}

	const FStop Stops[] = {
		{ TEXT("flood"), EAeroDisasterType::Flood, EAeroWeatherPreset::Rain, 300, 11000 },
		{ TEXT("fire"), EAeroDisasterType::ForestFire, EAeroWeatherPreset::PartlyCloudy, 130, 14000 },
		{ TEXT("landslide"), EAeroDisasterType::Landslide, EAeroWeatherPreset::Overcast, 70, 11000 },
		{ TEXT("quake"), EAeroDisasterType::Earthquake, EAeroWeatherPreset::Clear, 45, 13000 },
		{ TEXT("damage"), EAeroDisasterType::StructuralDamage, EAeroWeatherPreset::Clear, 285, 3800 },
		{ TEXT("storm"), EAeroDisasterType::StormDamage, EAeroWeatherPreset::Storm, 38, 9000 },
		{ TEXT("avalanche"), EAeroDisasterType::Avalanche, EAeroWeatherPreset::Snow, 26, 11000 } };

	FAutoConsoleCommandWithWorldAndArgs LookCommand(TEXT("aero.Look"),
		TEXT("aero.Look <flood|fire|landslide|quake|damage|storm|avalanche> [seconds]: watch a hazard from some seconds after it began."),
		FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World)
		{
			for (const FStop& Stop : Stops)
			{
				if (World && !Args.IsEmpty() && Args[0].Equals(Stop.Name, ESearchCase::IgnoreCase)) Look(*World, Stop, Args.Num() > 1 ? FCString::Atof(*Args[1]) : 0.0f);
			}
		}));

	FAutoConsoleCommandWithWorldAndArgs TourCommand(TEXT("aero.Tour"),
		TEXT("aero.Tour [seconds per view] [quit]: show every hazard in turn, early and at its height, and save a picture of each."),
		FConsoleCommandWithWorldAndArgsDelegate::CreateLambda([](const TArray<FString>& Args, UWorld* World)
		{
			if (!World) return;
			const float Every = Args.IsEmpty() ? 6.0f : FMath::Max(FCString::Atof(*Args[0]), 1.0f);
			for (int32 Index = 0; Index < 2 * UE_ARRAY_COUNT(Stops); ++Index)
			{
				const FStop& Stop = Stops[Index / 2];
				const float Seconds = Stop.Seconds * (Index % 2 ? 1.0f : 0.35f);
				FTimerHandle Show, Shoot;
				World->GetTimerManager().SetTimer(Show, FTimerDelegate::CreateWeakLambda(World, [World, &Stop, Seconds] { Look(*World, Stop, Seconds); }), Index * Every + 0.1f, false);
				const FString Name = FString::Printf(TEXT("tour_%s_%d.png"), Stop.Name, Index % 2);
				World->GetTimerManager().SetTimer(Shoot, FTimerDelegate::CreateWeakLambda(World, [Name] { FScreenshotRequest::RequestScreenshot(Name, false, false); }), (Index + 0.85f) * Every, false);
			}
			if (Args.Num() > 1 && Args[1].Equals(TEXT("quit"), ESearchCase::IgnoreCase))
			{
				FTimerHandle End;
				World->GetTimerManager().SetTimer(End, FTimerDelegate::CreateLambda([] { FPlatformMisc::RequestExit(false); }), 2 * UE_ARRAY_COUNT(Stops) * Every + 1.0f, false);
			}
		}));
}
