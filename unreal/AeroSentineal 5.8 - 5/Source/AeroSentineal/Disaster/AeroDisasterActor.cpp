// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroDisasterActor.h"

#include "Disaster/AeroHazardVisuals.h"
#include "Components/StaticMeshComponent.h"
#include "Materials/MaterialInstanceDynamic.h"

#include "Components/SceneComponent.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "World/AeroWeatherDirector.h"

AAeroDisasterActor::AAeroDisasterActor()
{
	PrimaryActorTick.bCanEverTick = false;

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	SetRootComponent(SceneRoot);
	SceneRoot->SetMobility(EComponentMobility::Movable);

	// A hazard is something to fly through and measure, never something to collide with: the airframe
	// is kinematic, so a blocking volume would only stop the drone reaching the anomaly it is
	// investigating.
	SetActorEnableCollision(false);
}

void AAeroDisasterActor::BeginPlay()
{
	Super::BeginPlay();

	if (InstanceId.IsEmpty())
	{
		// GetName() is unique within the world, which is what a join key has to be.
		InstanceId = GetName();
	}

	Origin = GetActorLocation();

	if (UWorld* World = GetWorld())
	{
		if (UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			Clock->OnEnvironmentSlice.AddUObject(this, &AAeroDisasterActor::AdvanceHazard);
		}
		if (UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			Disasters->RegisterInstance(this);
			ScenarioStartSimSeconds = Disasters->GetScenarioStartSimSeconds();
		}
	}

	ApplyDisasterState();

	UE_LOG(LogAeroSentinel, Log, TEXT("Disaster %s (%s) armed at %s: trigger +%.0f s, peak severity %.2f"),
		*InstanceId, *AeroDisasterNames::TypeToName(DisasterType), *Origin.ToCompactString(),
		TriggerDelaySimSeconds, PeakSeverity);
}

void AAeroDisasterActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	ChangeWorld(false);
	if (UWorld* World = GetWorld())
	{
		if (UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			Clock->OnEnvironmentSlice.RemoveAll(this);
		}
		if (UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			Disasters->UnregisterInstance(this);
		}
	}

	Super::EndPlay(EndPlayReason);
}

void AAeroDisasterActor::AdvanceHazard(float DeltaSeconds)
{
	UpdateLifecycle();
	ApplyDisasterState();
}

void AAeroDisasterActor::RefreshScenarioStart()
{
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			ScenarioStartSimSeconds = Disasters->GetScenarioStartSimSeconds();
		}
	}
}

void AAeroDisasterActor::EvaluateAt(double NowSimSeconds)
{
	// The scenario start moves when an episode is reset, so it is re-read rather than cached at BeginPlay.
	RefreshScenarioStart();

	ElapsedSimSeconds = NowSimSeconds - ScenarioStartSimSeconds - static_cast<double>(TriggerDelaySimSeconds);

	const float Trigger = FMath::Max(TriggerDurationSimSeconds, 1.0e-3f);
	const float Develop = FMath::Max(DevelopDurationSimSeconds, 1.0e-3f);
	const float PeakHold = FMath::Max(PeakDurationSimSeconds, 0.0f);
	const float Recede = FMath::Max(RecedeDurationSimSeconds, 1.0e-3f);

	if (ElapsedSimSeconds < 0.0)
	{
		Phase = EAeroDisasterPhase::Idle;
		SeverityFraction = 0.0f;
	}
	else if (ElapsedSimSeconds < Trigger)
	{
		// Present but almost no expression yet: the fire has caught, the river has not yet risen.
		Phase = EAeroDisasterPhase::Triggered;
		SeverityFraction = 0.05f * static_cast<float>(ElapsedSimSeconds / Trigger);
	}
	else if (ElapsedSimSeconds < Trigger + Develop)
	{
		Phase = EAeroDisasterPhase::Developing;
		const float LocalFraction = static_cast<float>((ElapsedSimSeconds - Trigger) / Develop);
		SeverityFraction = 0.05f + 0.95f * LocalFraction;
	}
	else if (ElapsedSimSeconds < Trigger + Develop + PeakHold)
	{
		Phase = EAeroDisasterPhase::Peak;
		SeverityFraction = 1.0f;
	}
	else if (ElapsedSimSeconds < Trigger + Develop + PeakHold + Recede)
	{
		Phase = EAeroDisasterPhase::Receding;
		const float LocalFraction = static_cast<float>((ElapsedSimSeconds - Trigger - Develop - PeakHold) / Recede);
		SeverityFraction = 1.0f - LocalFraction;
	}
	else
	{
		Phase = EAeroDisasterPhase::Terminated;
		SeverityFraction = 0.0f;
	}

	SeverityFraction = FMath::Clamp(SeverityFraction, 0.0f, 1.0f);
	Severity = SeverityFraction * FMath::Clamp(PeakSeverity, 0.0f, 1.0f);

	// The atmosphere drives how far the footprint reaches, so it is sampled on the same evaluation that
	// consumes it: the extent and the forcing behind it can never disagree.
	SampleEnvironmentForcing();

	// The footprint scales with the realised magnitude, so a mild event is also a SMALL event. A hazard
	// that has not started has no footprint at all: reporting its initial radius while Idle put a
	// phantom fire in the ground-truth timeline.
	const bool bInProgress = Phase != EAeroDisasterPhase::Idle && Phase != EAeroDisasterPhase::Terminated;
	AffectedRadiusCm = bInProgress ? ComputeAffectedRadiusCm(Severity) : 0.0f;
}

float AAeroDisasterActor::ComputeAffectedRadiusCm(float InSeverity) const
{
	return FMath::Lerp(InitialRadiusCm, MaxRadiusCm, InSeverity);
}

double AAeroDisasterActor::GetFrontAdvanceSeconds() const
{
	const double AdvanceWindow = static_cast<double>(TriggerDurationSimSeconds)
		+ static_cast<double>(DevelopDurationSimSeconds)
		+ static_cast<double>(PeakDurationSimSeconds);

	return FMath::Clamp(ElapsedSimSeconds, 0.0, FMath::Max(AdvanceWindow, 0.0));
}

const AAeroWeatherDirector* AAeroDisasterActor::GetWeatherDirector() const
{
	if (!bWeatherDirectorSearched)
	{
		bWeatherDirectorSearched = true;
		if (const UWorld* World = GetWorld())
		{
			CachedWeatherDirector = Cast<AAeroWeatherDirector>(
				UGameplayStatics::GetActorOfClass(World, AAeroWeatherDirector::StaticClass()));
		}
	}

	return CachedWeatherDirector.Get();
}

void AAeroDisasterActor::SampleEnvironmentForcing()
{
	// A level with no weather director still has to simulate: forcing stays at its neutral value (still
	// air, no rain) rather than being invented.
	if (const AAeroWeatherDirector* Weather = GetWeatherDirector())
	{
		const FAeroWeatherState& State = Weather->GetWeatherState();
		EnvironmentWindMps = FMath::Max(State.WindSpeedMps, 0.0f);
		EnvironmentPrecipitationMmPerHour = FMath::Max(State.PrecipitationMmPerHour, 0.0f);
		return;
	}

	EnvironmentWindMps = 0.0f;
	EnvironmentPrecipitationMmPerHour = 0.0f;
}

void AAeroDisasterActor::UpdateLifecycle()
{
	const UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	double Now = 0.0;
	if (const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
	{
		Now = Clock->GetSimulationSeconds();
	}

	EvaluateAt(Now);

	// Logged on the tick path only, so a sensor evaluating a past instant cannot make the log flip back
	// and forth between two phases.
	if (Phase != LoggedPhase)
	{
		LoggedPhase = Phase;
		UE_LOG(LogAeroSentinel, Log, TEXT("Disaster %s (%s) -> %s at sim %.1f s: severity %.2f, radius %.0f cm"),
			*InstanceId, *AeroDisasterNames::TypeToName(DisasterType),
			*AeroDisasterNames::PhaseToName(Phase), ElapsedSimSeconds, Severity, AffectedRadiusCm);
	}
}

void AAeroDisasterActor::ApplyDisasterState()
{
	const bool bActive = Severity > KINDA_SMALL_NUMBER;
	ChangeWorld(bActive);
	if (!AeroHazard::CanDraw()) return;
	if (IsHidden() == bActive) SetActorHiddenInGame(!bActive);
	if (bActive) DrawHazard();
}

float AAeroDisasterActor::GetReachedSeverity() const
{
	return Phase == EAeroDisasterPhase::Receding || Phase == EAeroDisasterPhase::Terminated ? FMath::Clamp(PeakSeverity, 0.0f, 1.0f) : Severity;
}

double AAeroDisasterActor::GetSecondsToSeverity(float Fraction) const
{
	return Fraction <= 0.05f ? TriggerDurationSimSeconds * FMath::Max(Fraction, 0.0f) / 0.05
		: TriggerDurationSimSeconds + DevelopDurationSimSeconds * (FMath::Min(Fraction, 1.0f) - 0.05) / 0.95;
}

float AAeroDisasterActor::GetTraceStrength() const
{
	return Phase == EAeroDisasterPhase::Receding ? FMath::Clamp(SeverityFraction / 0.12f, 0.0f, 1.0f) : 1.0f;
}

FVector AAeroDisasterActor::GetWindVelocity() const
{
	const AAeroWeatherDirector* Weather = GetWeatherDirector();
	return Weather ? Weather->GetWindVelocity() : FVector::ZeroVector;
}

FVector AAeroDisasterActor::GetFootprintCentre() const
{
	return Origin;
}

float AAeroDisasterActor::RadialFalloff(const FVector& WorldLocation) const
{
	if (Phase == EAeroDisasterPhase::Idle || Phase == EAeroDisasterPhase::Terminated)
	{
		return 0.0f;
	}

	const float Radius = FMath::Max(AffectedRadiusCm, 1.0f);
	const float Distance = FVector::Dist2D(WorldLocation, GetFootprintCentre());

	if (Distance > Radius)
	{
		return 0.0f;
	}

	return FMath::Clamp(1.0f - Distance / Radius, 0.0f, 1.0f);
}

FAeroGroundTruth AAeroDisasterActor::GetGroundTruthAtLocation(const FVector& WorldLocation) const
{
	FAeroGroundTruth Truth;

	if (Phase == EAeroDisasterPhase::Idle || Phase == EAeroDisasterPhase::Terminated)
	{
		// Nothing has happened here yet, or any more. Reporting None is the truth, not a default.
		return Truth;
	}

	const float DistanceCm = FVector::Dist2D(WorldLocation, GetFootprintCentre());
	if (DistanceCm > AffectedRadiusCm)
	{
		return Truth;
	}

	Truth.DisasterType = DisasterType;
	Truth.DisasterPhase = Phase;
	Truth.InstanceId = InstanceId;
	Truth.Severity = Severity;
	Truth.DistanceToOriginCm = DistanceCm;
	Truth.AffectedRadiusCm = AffectedRadiusCm;

	return Truth;
}

FAeroEnvironmentalDelta AAeroDisasterActor::GetEnvironmentalDeltaAt(const FVector& WorldLocation) const
{
	// A hazard with no atmospheric signature contributes nothing to a measurement.
	return FAeroEnvironmentalDelta();
}

float AAeroDisasterActor::GetSurfaceTemperatureDeltaCAt(const FVector& WorldLocation) const
{
	// The base hazard leaves the ground at ambient; each family that changes the surface overrides this.
	return 0.0f;
}

FAeroDisasterInstance AAeroDisasterActor::MakeInstanceSnapshot() const
{
	FAeroDisasterInstance Snapshot;
	Snapshot.InstanceId = InstanceId;
	Snapshot.DisasterType = DisasterType;
	Snapshot.Phase = Phase;
	Snapshot.Origin = GetFootprintCentre();
	Snapshot.Severity = Severity;
	Snapshot.AffectedRadiusCm = AffectedRadiusCm;
	Snapshot.ElapsedSimSeconds = ElapsedSimSeconds;

	// Ask the instance itself at its own centre, so the type-specific quantities come from the same
	// code path a sensor would use rather than being re-derived here.
	const FAeroGroundTruth SelfTruth = GetGroundTruthAtLocation(GetFootprintCentre());
	Snapshot.WaterDepthCm = SelfTruth.WaterDepthCm;
	Snapshot.FireIntensity = SelfTruth.FireIntensity;

	return Snapshot;
}

void AAeroDisasterActor::ResetForEpisode()
{
	Phase = EAeroDisasterPhase::Idle;
	Severity = 0.0f;
	SeverityFraction = 0.0f;
	AffectedRadiusCm = 0.0f;
	ElapsedSimSeconds = 0.0;
	LoggedPhase = EAeroDisasterPhase::Idle;

	ApplyDisasterState();
}
