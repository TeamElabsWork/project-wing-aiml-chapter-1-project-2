// Copyright AeroSentinel. All Rights Reserved.

#include "RL/AeroAgentBridgeSubsystem.h"

#include "Core/AeroLog.h"
#include "Core/AeroGeoSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Drone/AeroBatteryComponent.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Drone/AeroDronePawn.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Dom/JsonObject.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformTime.h"
#include "Kismet/GameplayStatics.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/CommandLine.h"
#include "Misc/EngineVersion.h"
#include "Misc/Parse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Sensors/AeroSensorComponent.h"
#include "Sensors/AeroWaterLevelSensorComponent.h"
#include "TimerManager.h"
#include "World/AeroWeatherDirector.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

namespace
{
	const TCHAR* BridgeDirectory = TEXT("Simulation/AgentBridge");
	const TCHAR* ActionFileName = TEXT("action.json");
	const TCHAR* ObservationFileName = TEXT("observation.json");

	/** Created 2026-11-28. */
	FString BridgeDir()
	{
		FString Override;
		if (FParse::Value(FCommandLine::Get(), TEXT("AeroBridgeDir="), Override))
		{
			return FPaths::ConvertRelativePathToFull(Override);
		}
		return FPaths::Combine(FPaths::ProjectDir(), BridgeDirectory);
	}

	TSharedPtr<FJsonObject> GeoPoint(const UWorld& World, const FVector& Position)
	{
		const auto* Geo = World.GetSubsystem<UAeroGeoSubsystem>();
		FGeographicCoordinates Point;
		if (!Geo || !Geo->EngineToGeographic(Position, Point)) return nullptr;
		auto Json = MakeShared<FJsonObject>();
		Json->SetNumberField(TEXT("lat"), Point.Latitude);
		Json->SetNumberField(TEXT("lon"), Point.Longitude);
		Json->SetNumberField(TEXT("alt_m"), Point.Altitude);
		return Json;
	}

	constexpr int64 WallSecond = ETimespan::TicksPerSecond;
	constexpr bool IsManagedRenewalWindow(int64 Issued, int64 Expiry, int64 LeaseDeadline, int64 Now)
	{
		return Issued <= LeaseDeadline && Issued <= Now && Now < Expiry && Expiry - Issued <= 5 * WallSecond;
	}

	// A two-second control lease may expire during a game-thread stall. The already queued
	// next action remains valid strictly until its own (at most five-second) wall deadline.
	static_assert(IsManagedRenewalWindow(WallSecond, 6 * WallSecond, 2 * WallSecond, 3 * WallSecond));
	static_assert(IsManagedRenewalWindow(2 * WallSecond, 7 * WallSecond, 2 * WallSecond, 3 * WallSecond));
	static_assert(!IsManagedRenewalWindow(2 * WallSecond + 1, 7 * WallSecond, 2 * WallSecond, 3 * WallSecond));
	static_assert(!IsManagedRenewalWindow(WallSecond, 6 * WallSecond, 2 * WallSecond, 6 * WallSecond));
	static_assert(!IsManagedRenewalWindow(WallSecond, 6 * WallSecond + 1, 2 * WallSecond, 3 * WallSecond));
	static_assert(!IsManagedRenewalWindow(WallSecond, 6 * WallSecond, 2 * WallSecond, 0));

	bool IsQueuedRenewal(const FJsonObject& Action, const FString& Instance, const FString& Session,
		const FString& Owner, int32 NextStep, FDateTime LeaseDeadline, FDateTime Now)
	{
		FString Value, IssuedText, ExpiryText;
		int32 Step;
		FDateTime Issued, Expiry;
		return Action.TryGetStringField(TEXT("instance"), Value) && Value == Instance &&
			Action.TryGetStringField(TEXT("session"), Value) && Value == Session &&
			Action.TryGetStringField(TEXT("owner"), Value) && Value == Owner &&
			Action.TryGetNumberField(TEXT("step"), Step) && Step == NextStep &&
			Action.TryGetStringField(TEXT("issued_utc"), IssuedText) && FDateTime::ParseIso8601(*IssuedText, Issued) &&
			Action.TryGetStringField(TEXT("expires_utc"), ExpiryText) && FDateTime::ParseIso8601(*ExpiryText, Expiry) &&
			IsManagedRenewalWindow(Issued.GetTicks(), Expiry.GetTicks(), LeaseDeadline.GetTicks(), Now.GetTicks());
	}

	void ConfigureScenarioInputs(const FJsonObject& Scenario, AAeroDronePawn& Drone, TArray<FString>& Unsupported)
	{
		Unsupported = {TEXT("region_id, grid/zone selection: Unreal uses the level's authored zone volumes"),
			TEXT("duration_s and speed_multiplier: the bridge advances time per action"),
			TEXT("sensor quality thresholds: evaluated in Python missions")};
		const auto* Disasters = Drone.GetWorld()->GetSubsystem<UAeroDisasterSubsystem>();
		const TSharedPtr<FJsonObject>* Sensors = nullptr;
		if (Scenario.TryGetObjectField(TEXT("sensors"), Sensors))
		{
			const TMap<FString, FString> Names = {{TEXT("RGB"), TEXT("rgb")}, {TEXT("Thermal"), TEXT("thermal")},
				{TEXT("WaterLevel"), TEXT("water_level")}, {TEXT("Rainfall"), TEXT("rainfall")},
				{TEXT("SoilMoisture"), TEXT("soil_moisture")}, {TEXT("Gas"), TEXT("gas")}, {TEXT("Weather"), TEXT("weather")}};
			TInlineComponentArray<UAeroSensorComponent*> Components(&Drone);
			for (UAeroSensorComponent* Sensor : Components)
			{
				const FString* Key = Names.Find(Sensor->SensorName);
				if (!Key) continue; // Native telemetry remains enabled.
				const TSharedPtr<FJsonObject>* Config = nullptr;
				const bool bEnabled = (*Sensors)->TryGetObjectField(*Key, Config);
				Sensor->SetSensorEnabled(bEnabled);
				if (!bEnabled) continue;
				double Value;
				if ((*Config)->TryGetNumberField(TEXT("interval_s"), Value) && FMath::IsFinite(Value))
				{
					Sensor->CaptureIntervalSimSeconds = FMath::Clamp(Value, 1.0, 300.0);
				}
				if (auto* Water = Cast<UAeroWaterLevelSensorComponent>(Sensor))
				{
					Water->SensorBiasCm = (*Config)->TryGetNumberField(TEXT("bias"), Value) ? FMath::Clamp(Value, -200.0, 200.0) * 100 : 0;
					Water->SensorNoiseSigmaCm = (*Config)->TryGetNumberField(TEXT("noise_sd"), Value) ? FMath::Clamp(Value, 0.0, 200.0) * 100 : 0;
					Water->DropoutProbability = (*Config)->TryGetNumberField(TEXT("dropout"), Value) ? FMath::Clamp(Value, 0.0, 1.0) : 0;
					Water->OutageStartScenarioSeconds = (*Config)->TryGetNumberField(TEXT("outage_start_s"), Value) ? Value : -1;
					Water->OutageEndScenarioSeconds = (*Config)->TryGetNumberField(TEXT("outage_end_s"), Value) ? Value : -1;
					Water->ResetScenarioNoise(Disasters ? Disasters->GetScenarioSeed() : 0);
				}
				else if (((*Config)->TryGetNumberField(TEXT("bias"), Value) && Value != 0) ||
					((*Config)->TryGetNumberField(TEXT("noise_sd"), Value) && Value != 0) ||
					((*Config)->TryGetNumberField(TEXT("dropout"), Value) && Value != 0) ||
					(*Config)->TryGetNumberField(TEXT("outage_start_s"), Value))
				{
					Unsupported.Add(FString::Printf(TEXT("sensors.%s: configured noise, bias and dropout"), **Key));
				}
			}
		}
		const TSharedPtr<FJsonObject>* Weather = nullptr;
		if (Scenario.TryGetObjectField(TEXT("weather"), Weather))
		{
			auto* Director = Cast<AAeroWeatherDirector>(UGameplayStatics::GetActorOfClass(
				Drone.GetWorld(), AAeroWeatherDirector::StaticClass()));
			if (!Director)
			{
				Unsupported.Add(TEXT("weather: the active level has no AeroWeatherDirector"));
				return;
			}
			FString Preset;
			(*Weather)->TryGetStringField(TEXT("preset"), Preset);
			Director->SetWeatherPreset(Preset == TEXT("storm") ? EAeroWeatherPreset::Storm : EAeroWeatherPreset::Clear, 0);
			Director->SetManualWeatherActive(true);
			double Value;
			if ((*Weather)->TryGetNumberField(TEXT("wind_speed_mps"), Value)) Director->SetWindSpeedMps(Value);
			else if (Preset == TEXT("dry_wind")) Director->SetWindSpeedMps(7.0f);
			if ((*Weather)->TryGetNumberField(TEXT("air_temperature_c"), Value)) Director->SetAirTemperatureC(Value);
			else if (Preset == TEXT("dry_wind")) Director->SetAirTemperatureC(34.0f);
			if ((*Weather)->TryGetNumberField(TEXT("rainfall_mm_h"), Value)) Director->SetPrecipitationMmPerHour(Value);
			if ((*Weather)->TryGetNumberField(TEXT("end_wind_speed_mps"), Value))
			{
				Unsupported.Add(TEXT("weather.end_wind_speed_mps: native bridge uses a fixed wind setting"));
			}
		}
	}
}

void UAeroAgentBridgeSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	// Editor-preview and commandlet worlds have no airframe to drive, so the bridge stays off there.
	const UWorld* World = GetWorld();
	const bool bPlayableWorld =
		World != nullptr &&
		(World->WorldType == EWorldType::Game || World->WorldType == EWorldType::PIE);

	if (bAutoStart && bPlayableWorld)
	{
		SetBridgeEnabled(true);
	}
}

void UAeroAgentBridgeSubsystem::Deinitialize()
{
	if (UWorld* World = GetWorld())
	{
		World->GetTimerManager().ClearTimer(PollTimer);
	}

	ReleaseClock();

	Super::Deinitialize();
}

void UAeroAgentBridgeSubsystem::SetBridgeEnabled(bool bEnabled)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	if (bBridgeEnabled == bEnabled)
	{
		return;
	}

	bBridgeEnabled = bEnabled;

	if (bEnabled)
	{
		if (!FMath::IsFinite(ActionDurationSeconds) ||
			ActionDurationSeconds < 0.02f ||
			ActionDurationSeconds > 5.0f)
		{
			UE_LOG(LogAeroSentinel, Warning,
				TEXT("Agent bridge action duration %.3f s is outside 0.02-5.0 s; it will be clamped."),
				ActionDurationSeconds);
		}
		IFileManager::Get().MakeDirectory(*BridgeDir(), true);

		// A stale action from a previous session must not fire as the first step of this one.
		LastActionPayload.Reset();
		FFileHelper::LoadFileToString(LastActionPayload, *GetActionFilePath());
		StepIndex = 0;
		SessionId.Reset();
		OwnerToken.Reset();
		InstanceId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
		ManagedRunId.Reset();

		const float Interval = 1.0f / FMath::Max(PollHz, 1.0f);
		World->GetTimerManager().SetTimer(PollTimer, this, &UAeroAgentBridgeSubsystem::PollBridge, Interval, true);

		UE_LOG(LogAeroSentinel, Log, TEXT("Agent bridge enabled: action=%s observation=%s at %.0f Hz"),
			*GetActionFilePath(), *GetObservationFilePath(), PollHz);
	}
	else
	{
		World->GetTimerManager().ClearTimer(PollTimer);
		ReleaseClock();

		// Hand the airframe back to its own mission rather than leaving it frozen under a dead policy.
		if (AAeroDronePawn* Drone = CachedDrone.Get())
		{
			Drone->ClearFlightCommand();
			Drone->SetExternalControlActive(false);
		}

		UE_LOG(LogAeroSentinel, Log, TEXT("Agent bridge disabled after %d step(s)."), StepIndex);
	}
}

FString UAeroAgentBridgeSubsystem::GetActionFilePath() const
{
	return FPaths::Combine(BridgeDir(), ActionFileName);
}

FString UAeroAgentBridgeSubsystem::GetObservationFilePath() const
{
	return FPaths::Combine(BridgeDir(), ObservationFileName);
}

float UAeroAgentBridgeSubsystem::GetStepDurationSeconds(const AAeroDronePawn* Drone) const
{
	const float Duration = FMath::IsFinite(ActionDurationSeconds) ? ActionDurationSeconds : 0.1f;
	const float LeaseSeconds = Drone ? FMath::Max(Drone->ExternalControlLeaseSeconds, 0.1f) : 2.0f;
	const float LeaseSafeDuration = FMath::Max(LeaseSeconds - 0.05f, 0.02f);
	return FMath::Min(FMath::Clamp(Duration, 0.02f, 5.0f), LeaseSafeDuration);
}

AAeroDronePawn* UAeroAgentBridgeSubsystem::ResolveDrone()
{
	if (AAeroDronePawn* Cached = CachedDrone.Get())
	{
		return Cached;
	}

	UWorld* World = GetWorld();
	if (!World)
	{
		return nullptr;
	}

	AAeroDronePawn* Drone = Cast<AAeroDronePawn>(
		UGameplayStatics::GetActorOfClass(World, AAeroDronePawn::StaticClass()));
	CachedDrone = Drone;
	return Drone;
}

void UAeroAgentBridgeSubsystem::PollBridge()
{
	if (!bBridgeEnabled)
	{
		return;
	}

	UAeroSimClockSubsystem* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>();
	if (!Clock)
	{
		return;
	}
	const FString ActionPath = GetActionFilePath();
	FString RawJson;
	TSharedPtr<FJsonObject> Action;
	if (FFileHelper::LoadFileToString(RawJson, *ActionPath) && RawJson != LastActionPayload)
	{
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(RawJson), Action)) Action.Reset();
	}
	if (!OwnerToken.IsEmpty())
	{
		const AAeroDronePawn* Drone = CachedDrone.Get();
		const double Lease = Drone ? FMath::Max(Drone->ExternalControlLeaseSeconds, 0.1f) : 0.;
		const bool bOverdue = !Drone || FPlatformTime::Seconds() - LastExchangeRealSeconds > Lease;
		// A stalled render/game thread can wake up with the *next* step already on disk.
		// Honor only this owner's timely, still-valid renewal, never a post-expiry revival.
		if (bOverdue && (!Drone || ManagedRunId.IsEmpty() || !Action.IsValid() ||
			!IsQueuedRenewal(*Action, InstanceId, SessionId, OwnerToken, StepIndex + 1,
				LastExchangeUtc + FTimespan::FromSeconds(Lease), FDateTime::UtcNow())))
		{
			if (!ManagedRunId.IsEmpty()) ExpiredManagedSession = SessionId;
			UE_LOG(LogAeroSentinel, Warning, TEXT("Agent bridge lease expired at step %d: no timely valid renewal; returning."), StepIndex);
			ReleaseClock();
			if (auto* Disasters = GetWorld()->GetSubsystem<UAeroDisasterSubsystem>())
			{
				Disasters->EndExperimentRecording(ManagedRunId);
			}
		}
	}
	const double WallNow = FPlatformTime::Seconds();
	if (WallNow - LastHeartbeatSeconds >= 0.75)
	{
		if (AAeroDronePawn* Drone = ResolveDrone())
		{
			WriteHeartbeat(*Drone);
			LastHeartbeatSeconds = WallNow;
		}
	}

	if (!Action.IsValid())
	{
		// Still being written. Only remember a parsed command after checking its identity.
		return;
	}

	AAeroDronePawn* Drone = ResolveDrone();
	if (!Drone)
	{
		return;
	}

	FString RequestedSession;
	if (!Action->TryGetStringField(TEXT("session"), RequestedSession) || RequestedSession.IsEmpty())
	{
		return;
	}
	int32 RequestedStep = StepIndex;
	if (!Action->TryGetNumberField(TEXT("step"), RequestedStep) || RequestedStep < 0)
	{
		return;
	}
	bool bReset = false;
	Action->TryGetBoolField(TEXT("reset"), bReset);
	FString RequestedOwner;
	if (!Action->TryGetStringField(TEXT("owner"), RequestedOwner))
	{
		RequestedOwner = RequestedSession;
	}
	FString ExpiryText;
	FDateTime Expiry;
	if (Action->TryGetStringField(TEXT("expires_utc"), ExpiryText) &&
		(!FDateTime::ParseIso8601(*ExpiryText, Expiry) || Expiry <= FDateTime::UtcNow()))
	{
		LastActionPayload = RawJson;
		return;
	}
	if (RequestedOwner.IsEmpty() || (!OwnerToken.IsEmpty() && RequestedOwner != OwnerToken))
	{
		return;
	}
	FString RequestedInstance;
	const bool bManaged = Action->TryGetStringField(TEXT("instance"), RequestedInstance);
	if ((bManaged && RequestedInstance != InstanceId) || (!bReset && !ManagedRunId.IsEmpty() && !bManaged))
	{
		return;
	}
	if (!bReset && bManaged && OwnerToken.IsEmpty() && RequestedSession == ExpiredManagedSession &&
		RequestedSession == SessionId && RequestedStep == StepIndex + 1)
	{
		LastActionPayload = RawJson;
		CommandId.Reset();
		Action->TryGetStringField(TEXT("command_id"), CommandId);
		WriteObservation(RequestedStep, TEXT("Unreal control lease expired without a timely valid renewal; the drone is returning"));
		return;
	}
	if (RequestedSession == SessionId && RequestedStep == StepIndex)
	{
		// The existing acknowledgement remains on disk. A repeated write cannot move the drone.
		LastActionPayload = RawJson;
		return;
	}

	if (bReset)
	{
		if (RequestedStep != 0)
		{
			return;
		}
	}
	else if (OwnerToken.IsEmpty() || RequestedSession != SessionId || RequestedStep != StepIndex + 1)
	{
		return;
	}

	double Vx = 0.0;
	double Vy = 0.0;
	double Vz = 0.0;
	double YawRate = 0.0;
	if (!bReset)
	{
		if (!Action->TryGetNumberField(TEXT("vx"), Vx) ||
			!Action->TryGetNumberField(TEXT("vy"), Vy) ||
			!Action->TryGetNumberField(TEXT("vz"), Vz) ||
			!Action->TryGetNumberField(TEXT("yaw_rate"), YawRate) ||
			!FMath::IsFinite(Vx) || !FMath::IsFinite(Vy) ||
			!FMath::IsFinite(Vz) || !FMath::IsFinite(YawRate))
		{
			return;
		}
	}

	if (bReset)
	{
		int32 ScenarioSeed = INDEX_NONE;
		double RawScenarioSeed = 0.0;
		if (Action->TryGetNumberField(TEXT("scenario_seed"), RawScenarioSeed))
		{
			if (!FMath::IsFinite(RawScenarioSeed) ||
				RawScenarioSeed < 0.0 ||
				RawScenarioSeed > static_cast<double>(MAX_int32) ||
				static_cast<double>(static_cast<int32>(RawScenarioSeed)) != RawScenarioSeed)
			{
				UE_LOG(LogAeroSentinel, Warning, TEXT("Agent bridge rejected an invalid scenario_seed."));
				return;
			}
			ScenarioSeed = static_cast<int32>(RawScenarioSeed);
		}

		const TSharedPtr<FJsonObject>* Scenario = nullptr;
		UnsupportedScenarioParameters.Reset();
		CommandId.Reset();
		Action->TryGetStringField(TEXT("command_id"), CommandId);
		ManagedRunId.Reset();
		if (Action->TryGetObjectField(TEXT("scenario"), Scenario))
		{
			FString RunId;
			FString Reason;
			UAeroDisasterSubsystem* Disasters = GetWorld()->GetSubsystem<UAeroDisasterSubsystem>();
			if (!Action->TryGetStringField(TEXT("run_id"), RunId) || !Disasters ||
				!Disasters->ApplyExperimentScenario(**Scenario, RunId, Reason))
			{
				SessionId = RequestedSession;
				StepIndex = 0;
				LastActionPayload = RawJson;
				WriteObservation(0, Reason.IsEmpty() ? TEXT("Scenario could not be applied") : Reason);
				return;
			}
			Drone->ResetEpisodeWithScenarioSeed(INDEX_NONE, false);
			ConfigureScenarioInputs(**Scenario, *Drone, UnsupportedScenarioParameters);
			if (bManaged)
			{
				ManagedRunId = RunId;
				double Multiplier = 1.;
				(*Scenario)->TryGetNumberField(TEXT("speed_multiplier"), Multiplier);
				ManagedSpeedMultiplier = FMath::Clamp(static_cast<float>(Multiplier), 1.f, 50.f);
				LastManagedStepSeconds = FMath::Min(0.05f * ManagedSpeedMultiplier, 0.5f);
				UnsupportedScenarioParameters.Remove(TEXT("duration_s and speed_multiplier: the bridge advances time per action"));
				UnsupportedScenarioParameters.Remove(TEXT("sensor quality thresholds: evaluated in Python missions"));
				CaptureBaselines.Reset();
				TInlineComponentArray<UAeroSensorComponent*> Components(Drone);
				for (const UAeroSensorComponent* Sensor : Components)
				{
					if (Sensor->IsSensorEnabled()) CaptureBaselines.Add(Sensor->SensorName, Sensor->SampleCount);
				}
				double InitialPct;
				if (Action->TryGetNumberField(TEXT("initial_battery_pct"), InitialPct) && Drone->GetBattery())
				{
					Drone->GetBattery()->SetStateOfChargeFraction(FMath::Clamp(InitialPct / 100., 0., 1.));
				}
			}
		}
		else
		{
			Drone->ResetEpisodeWithScenarioSeed(ScenarioSeed);
		}
		Drone->SetExternalControlActive(true);
		Drone->ClearFlightCommand();
		OwnerToken = RequestedOwner;
		LastExchangeRealSeconds = FPlatformTime::Seconds();
		LastExchangeUtc = FDateTime::UtcNow();
		ExpiredManagedSession.Reset();
		Clock->SetExternallyStepped(true);

		UE_LOG(LogAeroSentinel, Log,
			TEXT("Agent bridge: episode reset at step %d with scenario seed %d."),
			RequestedStep, ScenarioSeed);
		StepIndex = RequestedStep;
		SessionId = RequestedSession;
		LastActionPayload = RawJson;
		bTargetReached = false;
		WriteObservation(StepIndex);
		WriteHeartbeat(*Drone);
	}
	else
	{
		if (Clock->IsPaused())
		{
			return;
		}
		// At 1x give the renderer a new physical pose about every 50 ms. A slower render frame
		// can take a longer transition, still integrated through the clock's <=50 ms substeps.
		// Limit the largest transition so controls and queued camera samples stay responsive.
		const float FrameSeconds = FMath::Clamp(static_cast<float>(FApp::GetDeltaTime()), 0.05f, 0.25f);
		LastManagedStepSeconds = FMath::Min(FrameSeconds * ManagedSpeedMultiplier, 0.5f);
		const float StepDuration = !ManagedRunId.IsEmpty() ? LastManagedStepSeconds : GetStepDurationSeconds(Drone);
		FVector BodyVelocity(Vx, Vy, Vz);
		FVector Target;
		const TSharedPtr<FJsonObject>* Waypoint = nullptr;
		const bool bNavigate = !ManagedRunId.IsEmpty() && Action->TryGetObjectField(TEXT("target"), Waypoint);
		CommandId.Reset();
		Action->TryGetStringField(TEXT("command_id"), CommandId);
		bTargetReached = false;
		if (bNavigate)
		{
			const auto* Geo = GetWorld()->GetSubsystem<UAeroGeoSubsystem>();
			FGeographicCoordinates Coordinate, HomeCoordinate;
			const FVector Home = Drone->GetHomeLocation();
			double Altitude, Speed;
			if (!Geo || !Geo->EngineToGeographic(Home, HomeCoordinate) ||
				!(*Waypoint)->TryGetNumberField(TEXT("lat"), Coordinate.Latitude) ||
				!(*Waypoint)->TryGetNumberField(TEXT("lon"), Coordinate.Longitude) ||
				!(*Waypoint)->TryGetNumberField(TEXT("above_home_m"), Altitude) ||
				!(*Waypoint)->TryGetNumberField(TEXT("speed_mps"), Speed))
			{
				LastActionPayload = RawJson;
				WriteObservation(RequestedStep, TEXT("Invalid geographic waypoint or unavailable georeference"));
				return;
			}
			Coordinate.Altitude = HomeCoordinate.Altitude;
			if (!Geo->GeographicToEngine(Coordinate, Target)) return;
			Target.Z = Home.Z + Altitude * 100.;
			if (FMath::Abs(Target.X-Home.X) > Drone->MaxHorizontalRange || FMath::Abs(Target.Y-Home.Y) > Drone->MaxHorizontalRange ||
				Altitude*100. < Drone->MinAltitudeAboveHome || Altitude*100. > Drone->MaxAltitudeAboveHome ||
				Speed <= 0. || Speed*100. > Drone->MaxCommandedSpeed)
			{
				LastActionPayload = RawJson;
				WriteObservation(RequestedStep, TEXT("Waypoint or speed outside the native flight envelope"));
				return;
			}
			BodyVelocity = Drone->GetActorRotation().UnrotateVector(
				((Target - Drone->GetActorLocation()) / StepDuration).GetClampedToMaxSize(Speed * 100.));
		}
		Drone->SetExternalControlActive(true);
		Drone->ApplyFlightCommand(BodyVelocity, static_cast<float>(YawRate));

		StepIndex = RequestedStep;
		LastActionPayload = RawJson;
		Clock->AdvanceSimulationTime(StepDuration);
		bTargetReached = bNavigate && FVector::DistSquared(Target, Drone->GetActorLocation()) <= 4.0;
		Drone->ClearFlightCommand();
		Drone->ComputeStepReward();
		LastExchangeRealSeconds = FPlatformTime::Seconds();
		LastExchangeUtc = FDateTime::UtcNow();
		bool bStop = false;
		if (Action->TryGetBoolField(TEXT("stop"), bStop) && bStop)
		{
			ReleaseClock();
		}
		WriteObservation(StepIndex);
		if (bStop)
		{
			if (auto* Disasters = GetWorld()->GetSubsystem<UAeroDisasterSubsystem>())
			{
				Disasters->EndExperimentRecording(ManagedRunId);
			}
			WriteHeartbeat(*Drone);
		}
	}
}

void UAeroAgentBridgeSubsystem::WriteHeartbeat(AAeroDronePawn& Drone)
{
	const auto Home = GeoPoint(*GetWorld(), Drone.GetHomeLocation());
	if (!Home.IsValid() || !Drone.GetBattery()) return;
	const auto* Settings = GetDefault<UAeroSimSettings>();
	const auto* Battery = Drone.GetBattery();
	const auto Json = MakeShared<FJsonObject>();
	Json->SetStringField(TEXT("protocol"), TEXT("aero.mission-bridge/1"));
	Json->SetStringField(TEXT("instance"), InstanceId);
	Json->SetStringField(TEXT("level"), UGameplayStatics::GetCurrentLevelName(GetWorld()));
	Json->SetStringField(TEXT("utc"), FDateTime::UtcNow().ToIso8601());
	Json->SetBoolField(TEXT("busy"), !OwnerToken.IsEmpty());
	Json->SetStringField(TEXT("records_dir"), FPaths::ConvertRelativePathToFull(Settings->GetAbsoluteDatasetRoot()));
	Json->SetStringField(TEXT("drone_id"), Settings->DroneId);
	Json->SetObjectField(TEXT("home"), Home);
	Json->SetNumberField(TEXT("max_speed_mps"), Drone.MaxCommandedSpeed / 100.);
	Json->SetBoolField(TEXT("rendering"), FApp::CanEverRender());
	Json->SetNumberField(TEXT("max_range_m"), Drone.MaxHorizontalRange / 100.);
	Json->SetNumberField(TEXT("max_above_home_m"), Drone.MaxAltitudeAboveHome / 100.);
	Json->SetNumberField(TEXT("battery_pct_per_s"), Battery->CapacityWh > 0.f ?
		100. * FMath::Max(Battery->CruiseDrainWatts, Battery->ClimbDrainWatts) * Battery->TimeScaleMultiplier /
		(3600. * Battery->CapacityWh) : 100.);
	Json->SetStringField(TEXT("engine_version"), FEngineVersion::Current().ToString());
	FString Serialized;
	FJsonSerializer::Serialize(Json, TJsonWriterFactory<>::Create(&Serialized));
	const FString Path = FPaths::Combine(BridgeDir(), TEXT("status.json"));
	if (FFileHelper::SaveStringToFile(Serialized, *(Path + TEXT(".tmp")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		IFileManager::Get().Move(*Path, *(Path + TEXT(".tmp")), true, false, false, true);
	}
}

void UAeroAgentBridgeSubsystem::ReleaseClock()
{
	OwnerToken.Reset();
	if (UWorld* World = GetWorld())
	{
		if (UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			Clock->SetExternallyStepped(false);
		}
	}
	if (AAeroDronePawn* Drone = CachedDrone.Get(); Drone && Drone->IsExternalControlActive())
	{
		Drone->ClearFlightCommand();
		Drone->SetExternalControlActive(false);
		Drone->RequestReturn();
	}
}

void UAeroAgentBridgeSubsystem::WriteObservation(int32 Step, const FString& Error)
{
	AAeroDronePawn* Drone = CachedDrone.Get();
	if (!Drone)
	{
		return;
	}

	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetStringField(TEXT("session"), SessionId);
	Root->SetStringField(TEXT("instance"), InstanceId);
	Root->SetStringField(TEXT("command_id"), CommandId);
	Root->SetBoolField(TEXT("target_reached"), bTargetReached);
	Root->SetBoolField(TEXT("owns_drone"), !OwnerToken.IsEmpty());
	if (!ManagedRunId.IsEmpty() && OwnerToken.IsEmpty())
	{
		auto Counts = MakeShared<FJsonObject>();
		TInlineComponentArray<UAeroSensorComponent*> Components(Drone);
		for (const UAeroSensorComponent* Sensor : Components)
		{
			if (const int32* Baseline = CaptureBaselines.Find(Sensor->SensorName))
			{
				Counts->SetNumberField(Sensor->SensorName, Sensor->SampleCount - *Baseline);
			}
		}
		Root->SetObjectField(TEXT("capture_counts"), Counts);
	}
	const auto Point = GeoPoint(*GetWorld(), Drone->GetActorLocation());
	if (Point.IsValid()) Root->SetObjectField(TEXT("geographic_position"), Point);
	Root->SetNumberField(TEXT("above_home_m"), (Drone->GetActorLocation().Z - Drone->GetHomeLocation().Z) / 100.);
	if (Drone->GetBattery()) Root->SetNumberField(TEXT("battery_pct"), Drone->GetBattery()->GetStateOfChargeFraction() * 100.);
	if (const auto* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>())
	{
		Root->SetStringField(TEXT("captured_at"), Clock->GetSimulationUtcIso8601());
	}
	Root->SetNumberField(TEXT("step"), Step);
	if (!Error.IsEmpty())
	{
		Root->SetStringField(TEXT("command_error"), Error);
	}
	if (const UAeroDisasterSubsystem* Disasters = GetWorld()->GetSubsystem<UAeroDisasterSubsystem>())
	{
		Root->SetStringField(TEXT("scenario_run_id"), Disasters->GetScenarioRunId());
	}
	TArray<TSharedPtr<FJsonValue>> Unsupported;
	for (const FString& Setting : UnsupportedScenarioParameters)
	{
		Unsupported.Add(MakeShared<FJsonValueString>(Setting));
	}
	Root->SetArrayField(TEXT("unsupported_parameters"), Unsupported);
	Root->SetNumberField(TEXT("episode_seconds"), Drone->GetEpisodeSimSeconds());
	Root->SetNumberField(TEXT("goal_radius_cm"), Drone->GetEpisodeGoalRadiusCm());
	Root->SetNumberField(TEXT("state"), static_cast<int32>(Drone->GetDroneState()));

	const FVector Location = Drone->GetActorLocation();
	const FVector Home = Drone->GetHomeLocation();
	const FVector Velocity = Drone->CurrentVelocity;

	TArray<TSharedPtr<FJsonValue>> Position;
	Position.Add(MakeShared<FJsonValueNumber>(Location.X));
	Position.Add(MakeShared<FJsonValueNumber>(Location.Y));
	Position.Add(MakeShared<FJsonValueNumber>(Location.Z));
	Root->SetArrayField(TEXT("pos"), Position);

	TArray<TSharedPtr<FJsonValue>> HomeArray;
	HomeArray.Add(MakeShared<FJsonValueNumber>(Home.X));
	HomeArray.Add(MakeShared<FJsonValueNumber>(Home.Y));
	HomeArray.Add(MakeShared<FJsonValueNumber>(Home.Z));
	Root->SetArrayField(TEXT("home"), HomeArray);

	TArray<TSharedPtr<FJsonValue>> VelocityArray;
	VelocityArray.Add(MakeShared<FJsonValueNumber>(Velocity.X));
	VelocityArray.Add(MakeShared<FJsonValueNumber>(Velocity.Y));
	VelocityArray.Add(MakeShared<FJsonValueNumber>(Velocity.Z));
	Root->SetArrayField(TEXT("vel"), VelocityArray);

	Root->SetNumberField(TEXT("yaw"), Drone->GetActorRotation().Yaw);

	TArray<TSharedPtr<FJsonValue>> Observation;
	for (const float Value : Drone->GetObservationVector())
	{
		Observation.Add(MakeShared<FJsonValueNumber>(Value));
	}
	Root->SetArrayField(TEXT("obs"), Observation);

	Root->SetNumberField(TEXT("reward"), Drone->GetLastStepReward());
	Root->SetNumberField(TEXT("step_duration_seconds"), ManagedRunId.IsEmpty() ? GetStepDurationSeconds(Drone) : LastManagedStepSeconds);
	const bool bTerminated = ManagedRunId.IsEmpty() ? Drone->IsEpisodeTerminated() :
		(Drone->GetBattery() && Drone->GetBattery()->RemainingWh <= KINDA_SMALL_NUMBER);
	const bool bTruncated = ManagedRunId.IsEmpty() && Drone->IsEpisodeTruncated();
	Root->SetBoolField(TEXT("terminated"), bTerminated);
	Root->SetBoolField(TEXT("truncated"), bTruncated);
	Root->SetBoolField(TEXT("done"),
		bTerminated || bTruncated);

	FString Serialized;
	const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Serialized);
	if (!FJsonSerializer::Serialize(Root, Writer))
	{
		Writer->Close();
		UE_LOG(LogAeroSentinel, Error, TEXT("Failed to serialize agent bridge observation for step %d"), Step);
		return;
	}
	Writer->Close();

	const FString ObservationPath = GetObservationFilePath();
	const FString PendingPath = ObservationPath + TEXT(".tmp");
	if (!FFileHelper::SaveStringToFile(
		Serialized,
		*PendingPath,
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)
		|| !IFileManager::Get().Move(*ObservationPath, *PendingPath))
	{
		IFileManager::Get().Delete(*PendingPath);
		UE_LOG(LogAeroSentinel, Error, TEXT("Failed to publish agent bridge observation %s"), *ObservationPath);
	}
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAeroQueuedLeaseTest, "AeroSentinel.Bridge.QueuedLeaseRenewal",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAeroQueuedLeaseTest::RunTest(const FString& Parameters)
{
	const FDateTime Start(2026, 12, 1, 21, 0, 0);
	const FDateTime Deadline = Start + FTimespan::FromSeconds(2);
	const FDateTime Wake = Start + FTimespan::FromSeconds(3);
	FJsonObject Action;
	Action.SetStringField(TEXT("instance"), TEXT("world"));
	Action.SetStringField(TEXT("session"), TEXT("session"));
	Action.SetStringField(TEXT("owner"), TEXT("owner"));
	Action.SetNumberField(TEXT("step"), 157);
	Action.SetStringField(TEXT("issued_utc"), (Start + FTimespan::FromSeconds(1)).ToIso8601());
	Action.SetStringField(TEXT("expires_utc"), (Start + FTimespan::FromSeconds(6)).ToIso8601());
	auto Timely = [&](const FDateTime& Now) { return IsQueuedRenewal(Action, TEXT("world"), TEXT("session"),
		TEXT("owner"), 157, Deadline, Now); };
	TestTrue(TEXT("Render stall preserves an already queued valid next step"), Timely(Wake));
	TestFalse(TEXT("Expired step cannot renew"), Timely(Start + FTimespan::FromSeconds(7)));
	Action.SetStringField(TEXT("issued_utc"), (Deadline + FTimespan::FromMilliseconds(100)).ToIso8601());
	TestFalse(TEXT("Post-lease step cannot revive expired controller"), Timely(Wake));
	Action.SetStringField(TEXT("issued_utc"), Start.ToIso8601());
	Action.SetStringField(TEXT("expires_utc"), (Start + FTimespan::FromSeconds(5)).ToIso8601());
	Action.SetNumberField(TEXT("step"), 156);
	TestFalse(TEXT("Duplicate step cannot extend ownership"), Timely(Wake));
	return true;
}
#endif
