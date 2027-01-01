// Copyright AeroSentinel. All Rights Reserved.

#include "Drone/AeroDronePawn.h"
#include "Drone/AeroFlightReport.h"

#include "Camera/CameraComponent.h"
#include "Components/StaticMeshComponent.h"
#include "GameFramework/SpringArmComponent.h"
#include "UObject/ConstructorHelpers.h"
#include "Core/AeroLog.h"
#include "Drone/AeroBatteryComponent.h"
#include "Sensors/AeroRgbCameraComponent.h"
#include "Sensors/AeroThermalCameraComponent.h"
#include "Sensors/AeroWeatherSensorComponent.h"
#include "Sensors/AeroGasSensorComponent.h"
#include "Sensors/AeroWaterLevelSensorComponent.h"
#include "Sensors/AeroRainfallSensorComponent.h"
#include "Sensors/AeroSoilMoistureSensorComponent.h"
#include "Sensors/AeroSeismicSensorComponent.h"
#include "Sensors/AeroTelemetryComponent.h"
#include "Components/SceneComponent.h"
#include "Sensors/AeroRecordWriter.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Core/AeroGeoSubsystem.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroWeatherDirector.h"
#include "EngineUtils.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Blueprint/UserWidget.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "CollisionQueryParams.h"
#include "UObject/SoftObjectPath.h"

AAeroDronePawn::AAeroDronePawn()
{
	PrimaryActorTick.bCanEverTick = false;

	// The airframe is a possessed pawn that flies far outside the cell it was authored in.
	// Left spatially loaded, World Partition streams its cell out mid-flight and takes the
	// pawn with it: the player loses its view target (the HUD falls back to "NO AIRFRAME",
	// the chase camera freezes on a stale rotation) and the mission stops dead.
	SetIsSpatiallyLoaded(false);

	Body = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Body"));
	SetRootComponent(Body);
	Body->SetMobility(EComponentMobility::Movable);
	Body->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Body->SetGenerateOverlapEvents(false);

	// Built by Blender/scripts/build_survey_drone.py. Pivot is at the base of the skids, span 80 cm.
	static ConstructorHelpers::FObjectFinder<UStaticMesh> DroneMeshFinder(
		TEXT("/Game/AeroSentinel/Drone/SurveyDrone/SM_SurveyDrone_Body.SM_SurveyDrone_Body"));
	if (DroneMeshFinder.Succeeded())
	{
		Body->SetStaticMesh(DroneMeshFinder.Object);
	}

	const auto AddPart = [this](const FName Name, USceneComponent* Parent, UStaticMesh* Mesh)
	{
		UStaticMeshComponent* Part = CreateDefaultSubobject<UStaticMeshComponent>(Name);
		Part->SetupAttachment(Parent);
		Part->SetStaticMesh(Mesh);
		Part->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Part->SetGenerateOverlapEvents(false);
		Part->SetHiddenInSceneCapture(true);
		return Part;
	};
	static ConstructorHelpers::FObjectFinder<UStaticMesh> PropCcw(
		TEXT("/Game/AeroSentinel/Drone/SurveyDrone/SM_SurveyDrone_PropCCW.SM_SurveyDrone_PropCCW"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> PropCw(
		TEXT("/Game/AeroSentinel/Drone/SurveyDrone/SM_SurveyDrone_PropCW.SM_SurveyDrone_PropCW"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Plane(TEXT("/Engine/BasicShapes/Plane.Plane"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> DiscMaterial(
		TEXT("/Game/AeroSentinel/Drone/SurveyDrone/M_SurveyDrone_RotorDisc.M_SurveyDrone_RotorDisc"));
	for (int32 Index = 0; Index < 4; ++Index)
	{
		const FVector Hub(AeroFlight::FQuadrotor::RotorX(Index) * AeroAirframeData::RotorOffsetM * 100.0,
			AeroFlight::FQuadrotor::RotorY(Index) * AeroAirframeData::RotorOffsetM * 100.0,
			AeroAirframeData::RotorHubHeightM * 100.0);
		// Positive reaction torque on the airframe means the propeller turns anticlockwise from above.
		Rotors[Index] = AddPart(*FString::Printf(TEXT("Rotor%d"), Index), Body,
			AeroFlight::FQuadrotor::RotorSpin(Index) > 0.0 ? PropCcw.Object : PropCw.Object);
		Rotors[Index]->SetRelativeLocation(Hub);
		RotorDiscs[Index] = AddPart(*FString::Printf(TEXT("RotorDisc%d"), Index), Body, Plane.Object);
		RotorDiscs[Index]->SetRelativeLocation(Hub);
		RotorDiscs[Index]->SetRelativeScale3D(FVector(AeroAirframeData::RotorRadiusM * 2.0));
		RotorDiscs[Index]->SetMaterial(0, DiscMaterial.Object);
		RotorDiscs[Index]->SetCastShadow(false);
		RotorDiscs[Index]->SetVisibility(false);
	}

	CameraBoom = CreateDefaultSubobject<USpringArmComponent>(TEXT("CameraBoom"));
	CameraBoom->SetupAttachment(Body);
	CameraBoom->TargetArmLength = ThirdPersonArmLength;
	CameraBoom->bDoCollisionTest = false;
	CameraBoom->bUsePawnControlRotation = false;

	ViewCamera = CreateDefaultSubobject<UCameraComponent>(TEXT("ViewCamera"));
	ViewCamera->SetupAttachment(CameraBoom);
	ViewCamera->bUsePawnControlRotation = false;

	ApplyCameraMount();

	Battery = CreateDefaultSubobject<UAeroBatteryComponent>(TEXT("Battery"));

	// Sensors ride their own gimbal mount, not the camera boom: pulling the viewing camera back must
	// not drag the sensor backwards with it.
	SensorMount = CreateDefaultSubobject<USceneComponent>(TEXT("SensorMount"));
	SensorMount->SetupAttachment(Body);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> PodMesh(
		TEXT("/Game/AeroSentinel/Drone/SurveyDrone/SM_SurveyDrone_Gimbal.SM_SurveyDrone_Gimbal"));
	GimbalPod = AddPart(TEXT("GimbalPod"), SensorMount, PodMesh.Object);

	RgbCamera = CreateDefaultSubobject<UAeroRgbCameraComponent>(TEXT("RgbCamera"));
	RgbCamera->SetupAttachment(SensorMount);

	ThermalCamera = CreateDefaultSubobject<UAeroThermalCameraComponent>(TEXT("ThermalCamera"));
	ThermalCamera->SetupAttachment(SensorMount);

	WeatherSensor = CreateDefaultSubobject<UAeroWeatherSensorComponent>(TEXT("WeatherSensor"));
	WeatherSensor->SetupAttachment(Body);

	GasSensor = CreateDefaultSubobject<UAeroGasSensorComponent>(TEXT("GasSensor"));
	GasSensor->SetupAttachment(Body);

	WaterLevelSensor = CreateDefaultSubobject<UAeroWaterLevelSensorComponent>(TEXT("WaterLevelSensor"));
	WaterLevelSensor->SetupAttachment(Body);

	RainfallSensor = CreateDefaultSubobject<UAeroRainfallSensorComponent>(TEXT("RainfallSensor"));
	RainfallSensor->SetupAttachment(Body);

	SoilMoistureSensor = CreateDefaultSubobject<UAeroSoilMoistureSensorComponent>(TEXT("SoilMoistureSensor"));
	SoilMoistureSensor->SetupAttachment(Body);

	SeismicSensor = CreateDefaultSubobject<UAeroSeismicSensorComponent>(TEXT("SeismicSensor"));
	SeismicSensor->SetupAttachment(Body);

	Telemetry = CreateDefaultSubobject<UAeroTelemetryComponent>(TEXT("Telemetry"));
	Telemetry->SetupAttachment(Body);

	AutoPossessAI = EAutoPossessAI::Disabled;

	// Resolved lazily in ShowHUD(): the widget blueprint derives from UAeroHUDWidget, so it cannot
	// exist at the moment this module is compiled.
	HudWidgetClass = TSoftClassPtr<UUserWidget>(
		FSoftObjectPath(TEXT("/Game/AeroSentinel/UI/WBP_AeroHUD.WBP_AeroHUD_C")));
}

void AAeroDronePawn::BeginPlay()
{
	Super::BeginPlay();

	// Keep the PPO episode length consistent even when a Blueprint has a saved override.
	MaxEpisodeSimSeconds = 60.0f;

	if (UAeroSimClockSubsystem* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>())
	{
		Clock->OnMovementSlice.AddUObject(this, &AAeroDronePawn::AdvanceFlight);
	}
	ApplyCameraMount();

	// A placed actor can carry pitch and roll from however it was dropped into the level. The
	// airframe starts level, and an inherited roll of 180 renders the whole chase view upside down
	// while the inherited pitch stacks on top of the camera's own framing.
	SnapUpright();

	ShowHUD();

	if (Battery)
	{
		Battery->OnReserveReached.AddDynamic(this, &AAeroDronePawn::HandleReserveReached);
	}

	if (HomeLocation.IsNearlyZero())
	{
		HomeLocation = GetActorLocation();
	}

	if (PatrolPoints.Num() == 0)
	{
		BuildDefaultPatrolLoop();
	}

	// Deliberately no SetDroneState(Docked) here: the docking station launches the airframe from its
	// own BeginPlay, which can run before this one, and forcing the state back would silently cancel
	// that launch. DroneState already defaults to Docked.

	UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s docked at home %s, %d patrol points, cruise altitude %.0f cm"),
		*GetName(), *HomeLocation.ToCompactString(), PatrolPoints.Num(), CruiseAltitude);
}

void AAeroDronePawn::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	FinishFlightReport(TEXT("end_play"));
	if (UAeroSimClockSubsystem* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>())
	{
		Clock->OnMovementSlice.RemoveAll(this);
	}
	Super::EndPlay(EndPlayReason);
}

void AAeroDronePawn::AdvanceFlight(float DeltaSeconds)
{
	StateElapsed += DeltaSeconds;

	if (bCrashed)
	{
		AdvancePhysics(FVector::ZeroVector, 0.0f, DeltaSeconds);
		CrashedSeconds += DeltaSeconds;
		// An agent sees the crash and must reset. An unattended patrol is recovered to the dock.
		if (!bExternalControlActive && CrashedSeconds >= 30.0f)
		{
			UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s recovered to the dock after its crash"), *GetName());
			bCrashed = false;
			SetActorLocation(HomeLocation);
			SnapUpright();
			ResetPhysics();
			SetDroneState(EAeroDroneState::Charging);
		}
		return;
	}

	// External control suspends the mission FSM entirely: the policy owns the airframe, and no
	// autonomous state may fight it for the position.
	if (bExternalControlActive)
	{
		const UWorld* World = GetWorld();
		const double Now = World ? World->GetRealTimeSeconds() : LastExternalControlCommandTimeSeconds;
		const double LeaseSeconds = FMath::Max(ExternalControlLeaseSeconds, 0.1f);
		if (Now - LastExternalControlCommandTimeSeconds <= LeaseSeconds)
		{
			const FRotator Heading(0.0f, GetActorRotation().Yaw, 0.0f);
			const FVector Velocity = bNavigating
				? GuidanceVelocity(NavigationTarget, NavigationSpeed)
				: Heading.RotateVector(CommandedBodyVelocity);
			AdvancePhysics(LimitToEnvelope(Velocity), CommandedYawRateDegPerSec, DeltaSeconds);
			return;
		}

		UE_LOG(LogAeroSentinel, Warning,
			TEXT("Drone %s external-control lease expired; handing back to the return mission."),
			*GetName());
		ClearFlightCommand();
		SetExternalControlActive(false);
		RequestReturn();
	}

	switch (DroneState)
	{
	case EAeroDroneState::Docked:
		// On the pad with a full pack: start the next cycle without being asked, so an
		// unattended session keeps producing patrols.
		if (bAutoRelaunchOnFullCharge && (!Battery || Battery->IsFull()) && StateElapsed >= DockedDwellSeconds
			&& GetReferenceWindMps() <= MaxOperatingWindMps)
		{
			SetDroneState(EAeroDroneState::TakingOff);
		}
		break;

	case EAeroDroneState::TakingOff:
		if (StateElapsed >= SpinUpSeconds)
		{
			SetDroneState(EAeroDroneState::Ascending);
		}
		break;

	case EAeroDroneState::Ascending:
	{
		const FVector Target(HomeLocation.X, HomeLocation.Y, HomeLocation.Z + CruiseAltitude);
		MoveTowards(Target, VerticalSpeed, DeltaSeconds);

		if (FMath::Abs(GetActorLocation().Z - Target.Z) <= ArrivalRadius)
		{
			SetDroneState(PatrolPoints.Num() > 0 ? EAeroDroneState::Patrolling : EAeroDroneState::Idle);
		}
		break;
	}

	case EAeroDroneState::Patrolling:
	{
		if (PatrolPoints.Num() == 0)
		{
			SetDroneState(EAeroDroneState::Idle);
			break;
		}

		// A mission is a lap of the patrol area and a return, not an endless circuit. The ground truth
		// timeline, the recharge cycle and the docking state all assume the airframe comes back.
		const bool bOutOfPatrolTime = MaxPatrolSeconds > 0.0f && StateElapsed >= MaxPatrolSeconds;
		const bool bTooWindy = GetReferenceWindMps() > MaxOperatingWindMps;
		if (bOutOfPatrolTime || bTooWindy || PatrolLapsCompleted >= PatrolLapsBeforeReturn)
		{
			UE_LOG(LogAeroSentinel, Log,
				TEXT("Drone %s broke off patrol after %d lap(s) / %.0f s%s: returning to dock"),
				*GetName(), PatrolLapsCompleted, StateElapsed, bTooWindy ? TEXT(" in unsafe wind") : TEXT(""));
			SetDroneState(EAeroDroneState::Returning);
			MoveTowards(GetActiveWaypoint(), CruiseSpeed, DeltaSeconds);
			break;
		}

		const FVector Target = PatrolPoints[PatrolIndex];
		MoveTowards(Target, CruiseSpeed, DeltaSeconds);

		if (FVector::Dist(GetActorLocation(), Target) <= ArrivalRadius)
		{
			PatrolIndex = (PatrolIndex + 1) % PatrolPoints.Num();

			// Wrapping back to the first waypoint is what closes one lap of the patrol area.
			if (PatrolIndex == 0)
			{
				++PatrolLapsCompleted;
			}
		}
		break;
	}

	case EAeroDroneState::Investigating:
	{
		MoveTowards(InvestigateLocation, CruiseSpeed, DeltaSeconds);

		if (FVector::Dist(GetActorLocation(), InvestigateLocation) <= ArrivalRadius)
		{
			DwellRemaining -= DeltaSeconds;
			if (DwellRemaining <= 0.0f)
			{
				SetDroneState(PatrolPoints.Num() > 0 ? EAeroDroneState::Patrolling : EAeroDroneState::Idle);
			}
		}
		break;
	}

	case EAeroDroneState::Returning:
	{
		const FVector Target(HomeLocation.X, HomeLocation.Y, HomeLocation.Z + CruiseAltitude);
		MoveTowards(Target, CruiseSpeed, DeltaSeconds);

		if (FVector::Dist2D(GetActorLocation(), HomeLocation) <= ArrivalRadius)
		{
			SetDroneState(EAeroDroneState::Landing);
		}
		break;
	}

	case EAeroDroneState::Landing:
		MoveTowards(HomeLocation, VerticalSpeed, DeltaSeconds);
		if (HasReached(HomeLocation))
		{
			SetActorLocation(HomeLocation);
			SnapUpright();
			ResetPhysics();
			SetDroneState(EAeroDroneState::Charging);
		}
		break;

	case EAeroDroneState::Charging:
		// Docked needs both the minimum settle time and a full pack.
		if (StateElapsed >= ChargeSeconds && (!Battery || Battery->IsFull()))
		{
			SetDroneState(EAeroDroneState::Docked);
		}
		break;

	case EAeroDroneState::Idle:
		// Airborne with nowhere to go: the autopilot holds against the wind.
		AdvancePhysics(FVector::ZeroVector, 0.0f, DeltaSeconds);
		break;

	default:
		break;
	}
}

void AAeroDronePawn::BeginMission()
{
	if (DroneState == EAeroDroneState::Docked || DroneState == EAeroDroneState::Charging)
	{
		SetDroneState(EAeroDroneState::TakingOff);
	}
}

void AAeroDronePawn::RequestReturn()
{
	switch (DroneState)
	{
	case EAeroDroneState::Patrolling:
	case EAeroDroneState::Investigating:
	case EAeroDroneState::Idle:
	case EAeroDroneState::Ascending:
		SetDroneState(EAeroDroneState::Returning);
		break;
	default:
		break;
	}
}

void AAeroDronePawn::InvestigateAt(const FVector& WorldLocation, float DwellSeconds)
{
	if (DroneState == EAeroDroneState::Docked || DroneState == EAeroDroneState::Charging)
	{
		UE_LOG(LogAeroSentinel, Warning, TEXT("Drone %s cannot investigate while %s"),
			*GetName(), *UEnum::GetValueAsString(DroneState));
		return;
	}

	InvestigateLocation = WorldLocation;
	DwellRemaining = FMath::Max(0.0f, DwellSeconds);
	SetDroneState(EAeroDroneState::Investigating);
}

void AAeroDronePawn::SetPatrolPoints(const TArray<FVector>& InPoints)
{
	PatrolPoints = InPoints;
	PatrolIndex = 0;
}

void AAeroDronePawn::SetHomeLocation(const FVector& InHomeLocation)
{
	HomeLocation = InHomeLocation;

	if (PatrolPoints.Num() == 0)
	{
		BuildDefaultPatrolLoop();
	}
}

FString AAeroDronePawn::GetDroneId() const
{
	const FString& Id = GetDefault<UAeroSimSettings>()->DroneId;
	return FleetIndex > 0 ? FString::Printf(TEXT("%s-%d"), *Id, FleetIndex + 1) : Id;
}

AAeroDronePawn* AAeroDronePawn::FindPrimary(const UWorld* World)
{
	if (World)
	{
		for (TActorIterator<AAeroDronePawn> It(World); It; ++It)
		{
			if (It->FleetIndex == 0) return *It;
		}
	}
	return nullptr;
}

void AAeroDronePawn::HandleReserveReached()
{
	switch (DroneState)
	{
	case EAeroDroneState::Patrolling:
	case EAeroDroneState::Investigating:
	case EAeroDroneState::Idle:
	case EAeroDroneState::Ascending:
		UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s breaking off: battery reserve reached"), *GetName());
		SetDroneState(EAeroDroneState::Returning);
		break;

	default:
		break;
	}
}

void AAeroDronePawn::ApplyCameraMount()
{
	if (CameraBoom)
	{
		// The chase camera rides higher than the gimbal mount. The vertical offset is applied to the
		// boom alone: CameraOffset is shared with SensorMount, and raising the sensor would move what
		// the airframe measures from.
		const FVector BoomOffset = CameraOffset
			+ FVector(0.0f, 0.0f, bThirdPersonView ? ThirdPersonVerticalOffset : 0.0f);

		CameraBoom->SetRelativeLocation(BoomOffset);
		CameraBoom->TargetArmLength = bThirdPersonView ? ThirdPersonArmLength : 0.0f;
	}

	if (ViewCamera)
	{
		// Third person is a viewing choice and gets its own framing. The gimbal view stays aligned with
		// the sensors, so the preview keeps framing exactly what is being captured.
		ViewCamera->SetRelativeRotation(bThirdPersonView
			? FRotator(ThirdPersonPitch, 0.0f, 0.0f) : CameraRotation);
		ViewCamera->SetFieldOfView(bThirdPersonView ? ThirdPersonFov : GimbalFov);
	}

	// Sensors sit on their own gimbal mount, so the boom's arm length is purely a viewing choice and
	// never moves what the airframe is measuring from.
	if (SensorMount)
	{
		SensorMount->SetRelativeLocation(CameraOffset);
		SensorMount->SetRelativeRotation(CameraRotation);
	}

	StabilizeGimbal();
}

void AAeroDronePawn::StabilizeGimbal()
{
	const FQuat Heading = FRotator(0.0f, GetActorRotation().Yaw, 0.0f).Quaternion();
	if (SensorMount)
	{
		SensorMount->SetWorldRotation(Heading * CameraRotation.Quaternion());
	}
	if (CameraBoom)
	{
		CameraBoom->SetWorldRotation(Heading);
	}
}

void AAeroDronePawn::SetThirdPerson(bool bEnabled)
{
	bThirdPersonView = bEnabled;
	ApplyCameraMount();
}

float AAeroDronePawn::GetViewFieldOfView() const
{
	return bThirdPersonView ? ThirdPersonFov : GimbalFov;
}

void AAeroDronePawn::SetViewFieldOfView(float NewFov)
{
	// Clamped to a range that still renders: below ~20 the world reads as a telescope, above ~130 the
	// projection distortion makes the horizon unusable for judging where the airframe is.
	const float Clamped = FMath::Clamp(NewFov, 20.0f, 130.0f);

	if (bThirdPersonView)
	{
		ThirdPersonFov = Clamped;
	}
	else
	{
		GimbalFov = Clamped;
	}

	ApplyCameraMount();
}

void AAeroDronePawn::PossessedBy(AController* NewController)
{
	Super::PossessedBy(NewController);

	// A pawn can be spawned before a local player exists, so the HUD is attempted here as well as in
	// BeginPlay. ShowHUD() is idempotent, so whichever runs second is a no-op.
	ShowHUD();
}

void AAeroDronePawn::ShowHUD()
{
	if (IsValid(HudWidget))
	{
		return;
	}

	UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return;
	}

	APlayerController* PC = World->GetFirstPlayerController();
	if (PC == nullptr)
	{
		return;
	}

	// Only the airframe the player is actually flying owns the HUD. A level can contain more than one
	// drone (a docking station deploys its own), and without this check every one of them added a full
	// HUD to the same viewport, stacking two copies of every readout on top of each other.
	if (PC->GetPawn() != this)
	{
		return;
	}

	UClass* WidgetClass = HudWidgetClass.LoadSynchronous();
	if (WidgetClass == nullptr)
	{
		UE_LOG(LogAeroSentinel, Warning,
			TEXT("HUD class %s did not load; flying without a HUD."), *HudWidgetClass.ToString());
		return;
	}

	HudWidget = CreateWidget<UUserWidget>(PC, WidgetClass);
	if (HudWidget == nullptr)
	{
		UE_LOG(LogAeroSentinel, Warning, TEXT("HUD widget %s could not be created."),
			*WidgetClass->GetName());
		return;
	}

	HudWidget->AddToViewport();
	UE_LOG(LogAeroSentinel, Log, TEXT("HUD %s added to viewport."), *WidgetClass->GetName());
}

void AAeroDronePawn::SetExternalControlActive(bool bActive)
{
	if (bExternalControlActive == bActive)
	{
		return;
	}

	bExternalControlActive = bActive;
	bNavigating = false;
	CommandedBodyVelocity = FVector::ZeroVector;
	CommandedYawRateDegPerSec = 0.0f;
	StateElapsed = 0.0f;
	if (bActive)
	{
		const UWorld* World = GetWorld();
		LastExternalControlCommandTimeSeconds = World ? World->GetRealTimeSeconds() : 0.0;
		SetDroneState(EAeroDroneState::Patrolling);
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s external control %s at %s"),
		*GetName(), bActive ? TEXT("engaged") : TEXT("released"), *GetActorLocation().ToCompactString());
}

void AAeroDronePawn::ApplyFlightCommand(const FVector& BodyVelocity, float YawRateDegPerSec)
{
	// A policy that starts commanding without an explicit handover is taken to mean it wants control.
	if (!bExternalControlActive)
	{
		SetExternalControlActive(true);
	}

	bNavigating = false;
	CommandedBodyVelocity = BodyVelocity.GetClampedToMaxSize(FMath::Max(MaxCommandedSpeed, 0.0f));
	CommandedYawRateDegPerSec = FMath::Clamp(YawRateDegPerSec, -TurnRate, TurnRate);
	const UWorld* World = GetWorld();
	LastExternalControlCommandTimeSeconds = World ? World->GetRealTimeSeconds() : LastExternalControlCommandTimeSeconds;
}

void AAeroDronePawn::ApplyNavigationTarget(const FVector& Target, float Speed)
{
	ApplyFlightCommand(FVector::ZeroVector, 0.0f);
	bNavigating = true;
	NavigationTarget = Target;
	NavigationSpeed = FMath::Clamp(Speed, 0.0f, FMath::Max(MaxCommandedSpeed, 0.0f));
}

void AAeroDronePawn::ClearFlightCommand()
{
	bNavigating = false;
	CommandedBodyVelocity = FVector::ZeroVector;
	CommandedYawRateDegPerSec = 0.0f;
}

FVector AAeroDronePawn::GetActiveWaypoint() const
{
	if (bExternalControlActive)
	{
		return RLGoalLocation;
	}

	switch (DroneState)
	{
	case EAeroDroneState::Patrolling:
		return PatrolPoints.IsValidIndex(PatrolIndex) ? PatrolPoints[PatrolIndex] : GetActorLocation();

	case EAeroDroneState::Investigating:
		return InvestigateLocation;

	case EAeroDroneState::Ascending:
	case EAeroDroneState::Returning:
		return FVector(HomeLocation.X, HomeLocation.Y, HomeLocation.Z + CruiseAltitude);

	case EAeroDroneState::Landing:
		return HomeLocation;

	default:
		return GetActorLocation();
	}
}

FAeroRLObservation AAeroDronePawn::GetObservation() const
{
	FAeroRLObservation Observation;

	const FVector Location = GetActorLocation();
	Observation.Location = Location;
	Observation.LocationRelativeToHome = Location - HomeLocation;
	Observation.Rotation = GetActorRotation();
	Observation.Velocity = CurrentVelocity;
	Observation.AltitudeAboveHomeCm = Location.Z - HomeLocation.Z;
	Observation.BatteryFraction = Battery ? Battery->GetStateOfChargeFraction() : 0.0f;
	Observation.DistanceToWaypointCm = FVector::Dist(Location, GetActiveWaypoint());
	Observation.bExternalControl = bExternalControlActive;
	Observation.DroneState = UEnum::GetValueAsString(DroneState);

	FString RegionName;
	AeroRecord::ResolveRegion(GetWorld(), Location, Observation.RegionId, RegionName);

	// The structured result retains hazard context for diagnostics. The policy vector below excludes
	// these privileged labels and positions; its sensor channels come from the noisy sensor components.
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			FAeroDisasterInstance NearestInstance;
			float NearestDistanceCm = 0.0f;
			if (Disasters->FindNearestInstance(Location, NearestInstance, NearestDistanceCm))
			{
				Observation.NearestHazardType = NearestInstance.DisasterType;
				Observation.NearestHazardDistanceCm = NearestDistanceCm;
			}

			FAeroGroundTruth Truth;
			if (Disasters->GetGroundTruthAtLocation(Location, Truth))
			{
				Observation.HazardSeverityAtLocation = Truth.Severity;
			}

			FAeroEnvironmentalDelta Delta;
			Disasters->GetEnvironmentalDeltaAt(Location, Delta);
			Observation.LocalTemperatureDeltaC = Delta.TemperatureDeltaC;
			Observation.LocalPm25DeltaUgPerM3 = Delta.Pm25DeltaUgPerM3;
		}
	}

	if (WeatherSensor && WeatherSensor->HasMeasuredTemperature())
	{
		Observation.MeasuredTemperatureC = WeatherSensor->GetLastMeasuredTemperatureC();
	}
	if (GasSensor && GasSensor->HasMeasuredPm25())
	{
		Observation.MeasuredPm25UgPerM3 = GasSensor->GetLastMeasuredPm25UgPerM3();
	}

	return Observation;
}

TArray<float> AAeroDronePawn::GetObservationVector() const
{
	const FAeroRLObservation Observation = GetObservation();

	TArray<float> Vector;
	Vector.Reserve(21);

	Vector.Add(Observation.LocationRelativeToHome.X);
	Vector.Add(Observation.LocationRelativeToHome.Y);
	Vector.Add(Observation.LocationRelativeToHome.Z);
	Vector.Add(Observation.Velocity.X);
	Vector.Add(Observation.Velocity.Y);
	Vector.Add(Observation.Velocity.Z);
	Vector.Add(Observation.Rotation.Yaw);
	Vector.Add(Observation.AltitudeAboveHomeCm);
	Vector.Add(Observation.BatteryFraction);
	const FVector RelativeGoal = RLGoalLocation - Observation.Location;
	Vector.Add(RelativeGoal.X);
	Vector.Add(RelativeGoal.Y);
	Vector.Add(RelativeGoal.Z);
	Vector.Add(Observation.MeasuredTemperatureC);
	Vector.Add(Observation.MeasuredPm25UgPerM3);

	Vector.Add(Observation.Rotation.Roll);
	Vector.Add(Observation.Rotation.Pitch);
	Vector.Add(FMath::RadiansToDegrees(Flight.BodyRate.Z));
	Vector.Add(Flight.WindVelocity.X);
	Vector.Add(Flight.WindVelocity.Y);
	Vector.Add(TraceRangeM(FVector::DownVector, 50.0f));
	const FVector Travel = CurrentVelocity.SizeSquared2D() > FMath::Square(50.0)
		? CurrentVelocity.GetSafeNormal2D()
		: FRotator(0.0f, Observation.Rotation.Yaw, 0.0f).Vector();
	Vector.Add(TraceRangeM(Travel, 50.0f));

	return Vector;
}

void AAeroDronePawn::ResetEpisode()
{
	ResetEpisodeWithScenarioSeed(INDEX_NONE);
}

void AAeroDronePawn::ResetEpisodeWithScenarioSeed(int32 ScenarioSeed, bool bResetScenario)
{
	FinishFlightReport(TEXT("episode_reset"));
	bExternalControlActive = false;
	CommandedBodyVelocity = FVector::ZeroVector;
	CommandedYawRateDegPerSec = 0.0f;
	CurrentVelocity = FVector::ZeroVector;

	bNavigating = false;
	bCrashed = false;
	SetActorLocation(HomeLocation, false);
	SetActorRotation(FRotator::ZeroRotator);
	ResetPhysics();

	PatrolIndex = 0;
	PatrolLapsCompleted = 0;
	DwellRemaining = 0.0f;
	StateElapsed = 0.0f;
	DroneState = EAeroDroneState::Docked;

	if (Battery)
	{
		Battery->SetStateOfChargeFraction(1.0f);
	}

	if (PatrolPoints.Num() == 0)
	{
		BuildDefaultPatrolLoop();
	}
	NextRLGoalIndex = FMath::Clamp(NextRLGoalIndex, 0, FMath::Max(PatrolPoints.Num() - 1, 0));
	if (PatrolPoints.Num() > 0)
	{
		RLGoalLocation = PatrolPoints[NextRLGoalIndex];
		NextRLGoalIndex = (NextRLGoalIndex + 1) % PatrolPoints.Num();
	}
	else
	{
		RLGoalLocation = FVector(HomeLocation.X, HomeLocation.Y, HomeLocation.Z + CruiseAltitude);
	}
	bEpisodeGoalReached = false;
	bEpisodeFailurePenalized = false;
	if (WeatherSensor)
	{
		WeatherSensor->ResetMeasuredTemperature();
	}
	if (GasSensor)
	{
		GasSensor->ResetMeasuredPm25();
	}

	// Reward baselines belong to the episode that just ended. Carrying them across would book the
	// teleport home as a step the policy took.
	LastRewardDistanceCm = 0.0f;
	LastRewardBatteryWh = 0.0f;
	bRewardDistanceValid = false;
	bRewardBatteryValid = false;
	LastStepReward = 0.0f;

	UWorld* World = GetWorld();

	if (const UAeroSimClockSubsystem* Clock = World ? World->GetSubsystem<UAeroSimClockSubsystem>() : nullptr)
	{
		EpisodeStartSimSeconds = Clock->GetSimulationSeconds();
	}

	// A fresh scenario per episode stops a policy memorising one fixed hazard layout. The seed chain is
	// deterministic, so a run started from the same seed replays the same sequence of episodes.
	if (World && bResetScenario)
	{
		if (UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			if (ScenarioSeed >= 0)
			{
				Disasters->ResetScenario(ScenarioSeed);
			}
			else if (bResetScenarioOnEpisodeReset)
			{
				Disasters->ResetScenario(Disasters->GetScenarioSeed() + 1);
			}
		}
	}

	// The scenario seed also fixes the airframe and the wind, so an episode replays exactly.
	const UAeroDisasterSubsystem* Scenario = World ? World->GetSubsystem<UAeroDisasterSubsystem>() : nullptr;
	const uint64 Seed = static_cast<uint64>(ScenarioSeed >= 0 ? ScenarioSeed : (Scenario ? Scenario->GetScenarioSeed() : 0))
		+ static_cast<uint64>(FleetIndex) * 0x9E3779B97F4A7C15ULL;
	AeroFlight::FRandom Random(Seed ^ 0xA3EF110DULL);
	if (ScenarioSeed >= 0)
	{
		RLGoalLocation = ChooseGoal(Random);
	}
	Flight.Airframe = Flight.Nominal;
	Flight.Wind.Reset(Seed, Random.Range(-UE_DOUBLE_PI, UE_DOUBLE_PI));
	if (bRandomizeEpisodeDynamics && (bResetScenario || FleetIndex > 0))
	{
		Flight.Airframe.MassKg *= Random.Range(0.92, 1.08);
		Flight.Airframe.ThrustCoefficient *= Random.Range(0.95, 1.05);
		Flight.Airframe.DragAreaM2 = Flight.Airframe.DragAreaM2 * Random.Range(0.8, 1.2);
		Flight.Airframe.MotorTimeConstantS *= Random.Range(0.8, 1.2);
		if (AAeroWeatherDirector* Director = FindWeather())
		{
			const double Wind = Random.Range(0.0, FMath::Max(MaxEpisodeWindMps, 0.0f));
			if (Director->IsFollowingLivingWorld())
			{
				Flight.Wind.Reset(Seed, Director->GetWindHeading());
			}
			else if (FleetIndex == 0) // one weather for all
			{
				Director->SetManualWeatherActive(true);
				Director->SetWindSpeedMps(static_cast<float>(Wind));
			}
		}
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Episode reset: %s docked at %s, episode clock starts at %.1f s"),
		*GetName(), *HomeLocation.ToCompactString(), EpisodeStartSimSeconds);
}

float AAeroDronePawn::ComputeStepReward()
{
	float Reward = 0.0f;

	const float CurrentDistanceCm = FVector::Dist(GetActorLocation(), GetActiveWaypoint());

	// Positive when the airframe closed on its waypoint during the step that just ended, negative when
	// it flew away. Nothing on the first call: there is no previous position to compare against.
	if (bRewardDistanceValid)
	{
		Reward += (LastRewardDistanceCm - CurrentDistanceCm) / 100.0f * RewardPerMeterClosed;
	}

	LastRewardDistanceCm = CurrentDistanceCm;
	bRewardDistanceValid = true;

	if (const UWorld* World = GetWorld())
	{
		if (const UAeroDisasterSubsystem* Disasters = World->GetSubsystem<UAeroDisasterSubsystem>())
		{
			FAeroDisasterInstance NearestInstance;
			float NearestDistanceCm = 0.0f;
			const float SafetyRadiusCm = FMath::Max(HazardSafetyRadiusCm, 0.0f);
			if (SafetyRadiusCm > 0.0f &&
				Disasters->FindNearestInstance(GetActorLocation(), NearestInstance, NearestDistanceCm) &&
				NearestDistanceCm < SafetyRadiusCm)
			{
				const float Proximity = 1.0f - NearestDistanceCm / SafetyRadiusCm;
				Reward -= FMath::Max(HazardProximityPenalty, 0.0f) * Proximity;
			}
		}
	}

	if (Battery)
	{
		const float RemainingWh = Battery->RemainingWh;

		// Only energy actually spent is charged for, so a recharge at the dock is not punished.
		if (bRewardBatteryValid)
		{
			Reward -= FMath::Max(0.0f, LastRewardBatteryWh - RemainingWh) * PenaltyPerWh;
		}

		LastRewardBatteryWh = RemainingWh;
		bRewardBatteryValid = true;
	}

	if (!bEpisodeGoalReached && CurrentDistanceCm <= EpisodeGoalRadiusCm)
	{
		Reward += RewardGoalReached;
		bEpisodeGoalReached = true;
	}

	if (IsEpisodeTerminated() && !bEpisodeGoalReached && !bEpisodeFailurePenalized)
	{
		Reward += RewardEpisodeFailure;
		bEpisodeFailurePenalized = true;
	}

	LastStepReward = Reward;
	return Reward;
}

bool AAeroDronePawn::IsEpisodeTerminated() const
{
	if (bEpisodeGoalReached || bCrashed)
	{
		return true;
	}

	// A flat pack is a forced landing: the episode is over, not merely long.
	if (Battery && Battery->RemainingWh <= KINDA_SMALL_NUMBER)
	{
		return true;
	}

	// The autopilot holds the floor of the envelope; a gust may dip through it, a real breach is lost control.
	return GetActorLocation().Z < HomeLocation.Z + MinAltitudeAboveHome - 300.0f;
}

bool AAeroDronePawn::IsEpisodeTruncated() const
{
	return MaxEpisodeSimSeconds > 0.0f && GetEpisodeSimSeconds() >= MaxEpisodeSimSeconds;
}

float AAeroDronePawn::GetEpisodeSimSeconds() const
{
	if (const UWorld* World = GetWorld())
	{
		if (const UAeroSimClockSubsystem* Clock = World->GetSubsystem<UAeroSimClockSubsystem>())
		{
			return static_cast<float>(Clock->GetSimulationSeconds() - EpisodeStartSimSeconds);
		}
	}

	return 0.0f;
}

void AAeroDronePawn::FinishFlightReport(const TCHAR* Reason)
{
	if (FlightReport)
	{
		FlightReport->Finish(Reason);
		FlightReport.Reset();
	}
}

void AAeroDronePawn::SetDroneState(EAeroDroneState NewState)
{
	if (DroneState == NewState)
	{
		return;
	}

	const EAeroDroneState Previous = DroneState;
	if (NewState == EAeroDroneState::Charging || NewState == EAeroDroneState::Docked)
	{
		FinishFlightReport(TEXT("landed"));
	}
	else if (!FlightReport)
	{
		FlightReport = FAeroFlightReport::Start(*GetWorld(), GetName());
	}
	DroneState = NewState;
	StateElapsed = 0.0f;

	// Every launch begins a fresh mission: first waypoint, no laps flown, and upright. The airframe
	// sits in the level by hand and can carry an arbitrary rotation on the placed actor.
	if (NewState == EAeroDroneState::TakingOff)
	{
		PatrolIndex = 0;
		PatrolLapsCompleted = 0;
		SnapUpright();
	}

	UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s: %s -> %s"),
		*GetName(),
		*UEnum::GetValueAsString(Previous),
		*UEnum::GetValueAsString(NewState));
}

void AAeroDronePawn::MoveTowards(const FVector& Target, float Speed, float DeltaSeconds)
{
	const FVector Location = GetActorLocation();

	// Follow the terrain. Raise the aim above everything on the next stretch, and where the climb cannot
	// be made in the distance left, slow down until it can.
	FVector Aim = Target;
	double SafeSpeed = Speed, Deficit = 0.0;
	const FVector Course = (Target - Location) * FVector(1.0, 1.0, 0.0);
	if (const double Distance = Course.Size(); Distance > 1000.0)
	{
		const double Reach = FMath::Min(Distance, FMath::Clamp(CurrentVelocity.Size2D() * 8.0, 3000.0, 15000.0));
		constexpr int32 Samples = 8;
		for (int32 Index = 0; Index <= Samples; ++Index)
		{
			const double Along = Reach * Index / Samples;
			double Surface;
			if (!FindSurface(Location + Course * (Along / Distance), Surface))
			{
				continue;
			}
			const double Floor = Surface + TerrainClearance;
			Aim.Z = FMath::Max(Aim.Z, Floor);
			if (const double Climb = Floor - Location.Z; Climb > 0.0)
			{
				Deficit = FMath::Max(Deficit, Climb);
				SafeSpeed = FMath::Min(SafeSpeed, FMath::Max(Along - 500.0, 0.0) * VerticalSpeed / Climb);
			}
		}
	}
	FVector Velocity = GuidanceVelocity(Aim, Speed);
	if (Deficit > 0.0)
	{
		Velocity.Z = FMath::Max(Velocity.Z, FMath::Min<double>(VerticalSpeed, Deficit));
		if (const double Horizontal = Velocity.Size2D(); Horizontal > SafeSpeed)
		{
			Velocity.X *= SafeSpeed / Horizontal;
			Velocity.Y *= SafeSpeed / Horizontal;
		}
	}

	// Look as far ahead as it takes to stop, and climb over whatever is there.
	const float Look = static_cast<float>(CurrentVelocity.SizeSquared()) / (2.0f * 300.0f) + 300.0f;
	const FVector Ahead = Velocity.GetSafeNormal() * FMath::Min<double>(Look, FVector::Dist(Location, Target));
	if (const UWorld* World = GetWorld(); World && Ahead.SizeSquared2D() > 1.0f)
	{
		FCollisionQueryParams Params(SCENE_QUERY_STAT(AeroDroneAvoidance), false, this);
		FHitResult Hit;
		const FVector Centre = Location + FVector(0.0f, 0.0f, CollisionAvoidanceRadius);
		if (World->SweepSingleByChannel(Hit, Centre, Centre + Ahead, FQuat::Identity, ECC_Visibility,
			FCollisionShape::MakeSphere(FMath::Max(1.0f, CollisionAvoidanceRadius)), Params))
		{
			Velocity = FVector(0.0f, 0.0f, FMath::Max(VerticalSpeed, CollisionAvoidanceLift));
		}
	}

	// Only steer on the horizontal plane: a pure climb or descent must not spin the airframe.
	const FVector ToTarget = Target - Location;
	float YawRate = 0.0f;
	if (ToTarget.SizeSquared2D() > FMath::Square(200.0))
	{
		const float Error = FMath::FindDeltaAngleDegrees(GetActorRotation().Yaw, static_cast<float>(ToTarget.Rotation().Yaw));
		YawRate = FMath::Clamp(2.0f * Error, -TurnRate, TurnRate);
	}
	AdvancePhysics(Velocity, YawRate, DeltaSeconds);
}

bool AAeroDronePawn::FindSurface(const FVector& Position, double& OutZ) const
{
	const UWorld* World = GetWorld();
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(AeroDroneSurface), false, this);
	FHitResult Hit;
	if (!World || !World->LineTraceSingleByChannel(Hit, FVector(Position.X, Position.Y, HomeLocation.Z + 100000.0),
		FVector(Position.X, Position.Y, HomeLocation.Z - 150000.0), ECC_Visibility, Params))
	{
		return false;
	}
	OutZ = Hit.ImpactPoint.Z;
	return true;
}

FVector AAeroDronePawn::ClearOfTerrain(const FVector& Target) const
{
	double Surface;
	if (FVector::Dist2D(Target, HomeLocation) < 1000.0 || !FindSurface(Target, Surface))
	{
		return Target;
	}
	return FVector(Target.X, Target.Y, FMath::Max(Target.Z, Surface + TerrainClearance));
}

FVector AAeroDronePawn::GuidanceVelocity(const FVector& Target, float Speed) const
{
	const FVector ToTarget = Target - GetActorLocation();
	const double Distance = ToTarget.Size();
	if (Distance <= UE_DOUBLE_KINDA_SMALL_NUMBER)
	{
		return FVector::ZeroVector;
	}
	// Proportional close in; further out, the speed from which 2 m/s^2 of braking still stops in time.
	const double Approach = FMath::Min3<double>(Speed, 0.8 * Distance, FMath::Sqrt(2.0 * 200.0 * Distance));
	FVector Velocity = ToTarget * (Approach / Distance);

	// Touch down rather than hover a hand's breadth over the deck.
	if (Target.Equals(HomeLocation, 1.0) && ToTarget.Size2D() < 100.0)
	{
		Velocity.Z = FMath::Min(Velocity.Z, -40.0);
	}
	return Velocity;
}

bool AAeroDronePawn::HasReached(const FVector& Target) const
{
	if (bCrashed)
	{
		return false;
	}
	if (Target.Equals(HomeLocation, 1.0))
	{
		return Flight.bOnFloor && FVector::Dist2D(GetActorLocation(), Target) <= 150.0;
	}
	return FVector::Dist(GetActorLocation(), Target) <= 150.0;
}

FVector AAeroDronePawn::LimitToEnvelope(const FVector& WorldVelocity) const
{
	// Slow down in time to stop at each face of the box, and fly back in if blown through it.
	const auto Limit = [](double Velocity, double Position, double Low, double High)
	{
		const auto Braking = [](double Room)
		{
			return Room > 0.0 ? FMath::Min(0.8 * Room, FMath::Sqrt(400.0 * Room)) : FMath::Max(0.8 * Room, -500.0);
		};
		return FMath::Clamp(Velocity, -Braking(Position - Low), FMath::Max(Braking(High - Position), -Braking(Position - Low)));
	};
	const FVector Offset = GetActorLocation() - HomeLocation;
	FVector Out(
		Limit(WorldVelocity.X, Offset.X, -MaxHorizontalRange, MaxHorizontalRange),
		Limit(WorldVelocity.Y, Offset.Y, -MaxHorizontalRange, MaxHorizontalRange),
		Limit(WorldVelocity.Z, Offset.Z, MinAltitudeAboveHome, MaxAltitudeAboveHome));
	// The deck itself is at the envelope floor, so landing on it must stay possible.
	if (Offset.Size2D() < 300.0)
	{
		Out.Z = FMath::Min(WorldVelocity.Z, Out.Z);
	}
	return Out;
}

float AAeroDronePawn::TraceRangeM(const FVector& Direction, float MaxRangeM) const
{
	const UWorld* World = GetWorld();
	if (!World)
	{
		return MaxRangeM;
	}
	FCollisionQueryParams Params(SCENE_QUERY_STAT(AeroDroneRange), false, this);
	FHitResult Hit;
	const FVector Start = GetActorLocation() + FVector(0.0f, 0.0f, 10.0f);
	const float Range = World->LineTraceSingleByChannel(Hit, Start, Start + Direction * MaxRangeM * 100.0f, ECC_Visibility, Params)
		? static_cast<float>(Hit.Distance) / 100.0f : MaxRangeM;

	// The dock is authored without collision, so its deck is measured rather than traced.
	if (Direction.Z < -0.99f && FVector::Dist2D(GetActorLocation(), HomeLocation) < 300.0)
	{
		const float Deck = static_cast<float>(Start.Z - HomeLocation.Z) / 100.0f;
		return Deck > 0.0f ? FMath::Min(Range, Deck) : Range;
	}
	return Range;
}

AAeroWeatherDirector* AAeroDronePawn::FindWeather() const
{
	if (!Weather.IsValid() && GetWorld())
	{
		if (TActorIterator<AAeroWeatherDirector> It(GetWorld()); It)
		{
			Weather = *It;
		}
	}
	return Weather.Get();
}

float AAeroDronePawn::GetReferenceWindMps() const
{
	const AAeroWeatherDirector* Director = FindWeather();
	return Director ? Director->GetWeatherState().WindSpeedMps : 0.0f;
}

FVector AAeroDronePawn::ChooseGoal(AeroFlight::FRandom& Random) const
{
	UWorld* World = GetWorld();
	const FCollisionShape Clearance = FCollisionShape::MakeSphere(1500.0f);
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(AeroDroneGoal), false, this);
	FVector Goal = HomeLocation + FVector(0.0f, 0.0f, CruiseAltitude);
	for (int32 Attempt = 0; Attempt < 16; ++Attempt)
	{
		const double Bearing = Random.Range(-UE_DOUBLE_PI, UE_DOUBLE_PI);
		const double Range = Random.Range(MinGoalRange, MaxGoalRange);
		FVector Candidate = HomeLocation + FVector(Range * FMath::Cos(Bearing), Range * FMath::Sin(Bearing), 0.0);
		const double Height = Random.Range(MinGoalAltitude, MaxGoalAltitude);
		if (FHitResult Ground; World && AAeroHighlandLandscape::TraceTerrain(*World, Candidate, Ground))
		{
			Candidate.Z = Ground.ImpactPoint.Z;
		}
		Candidate.Z += Height;
		// Keep a margin inside the envelope, so that a goal can be overshot without fighting its walls.
		const double AboveHome = Candidate.Z - HomeLocation.Z;
		if (AboveHome < MinAltitudeAboveHome + 3000.0 || AboveHome > MaxAltitudeAboveHome - 3000.0)
		{
			continue;
		}
		if (World && !World->OverlapAnyTestByChannel(Candidate, FQuat::Identity, ECC_Visibility, Clearance, Params) &&
			!World->LineTraceTestByChannel(Candidate + FVector(0.0f, 0.0f, 50000.0f), Candidate, ECC_Visibility, Params))
		{
			return Candidate;
		}
	}
	return Goal;
}

void AAeroDronePawn::ResetPhysics()
{
	const FVector Location = GetActorLocation();
	Flight.Reset(AeroFlight::FVec(Location.X / 100.0, Location.Y / 100.0, Location.Z / 100.0),
		FMath::DegreesToRadians(GetActorRotation().Yaw));
	PhysicsLocation = Location;
	CurrentVelocity = FVector::ZeroVector;
	if (Battery)
	{
		Battery->SetFlightLoadWatts(-1.0f);
	}
	AnimateRotors(0.0f);
}

void AAeroDronePawn::AnimateRotors(float DeltaSeconds)
{
	if (!FApp::CanEverRender())
	{
		return;
	}
	for (int32 Index = 0; Index < 4; ++Index)
	{
		const double Speed = Flight.RotorSpeed[Index];
		RotorAngleRad[Index] = FMath::Fmod(
			RotorAngleRad[Index] - AeroFlight::FQuadrotor::RotorSpin(Index) * Speed * DeltaSeconds, UE_DOUBLE_TWO_PI);
		const bool bBlurred = Speed > 100.0;
		Rotors[Index]->SetRelativeRotation(FRotator(0.0, FMath::RadiansToDegrees(RotorAngleRad[Index]), 0.0));
		Rotors[Index]->SetVisibility(!bBlurred);
		RotorDiscs[Index]->SetVisibility(bBlurred);
	}
}

void AAeroDronePawn::Crash(const TCHAR* Cause, float ImpactSpeed)
{
	if (bCrashed)
	{
		return;
	}
	bCrashed = true;
	CrashedSeconds = 0.0f;
	Flight.bMotorsEnabled = false;
	UE_LOG(LogAeroSentinel, Warning, TEXT("Drone %s crashed into %s at %.1f m/s, %s"),
		*GetName(), Cause, ImpactSpeed / 100.0f, *GetActorLocation().ToCompactString());
}

void AAeroDronePawn::AdvancePhysics(const FVector& WorldVelocity, float YawRateDegPerSec, float DeltaSeconds)
{
	if (!GetActorLocation().Equals(PhysicsLocation, 1.0))
	{
		ResetPhysics();
	}

	AeroFlight::FEnvironment Env;
	// The model tracks where the skids would be with the airframe level. The mesh, whose pivot is at
	// the skids, is placed below so that it tilts about the centre of mass instead of its feet.
	const FVector Start(Flight.Position.X * 100.0, Flight.Position.Y * 100.0, Flight.Position.Z * 100.0);
	if (!bHomeAltitudeKnown)
	{
		FGeographicCoordinates Home;
		const UAeroGeoSubsystem* Geo = GetWorld()->GetSubsystem<UAeroGeoSubsystem>();
		bHomeAltitudeKnown = Geo && Geo->EngineToGeographic(HomeLocation, Home);
		HomeAltitudeM = bHomeAltitudeKnown ? Home.Altitude : 0.0;
	}
	const AAeroWeatherDirector* Director = FindWeather();
	const FAeroWeatherState Air = Director ? Director->GetWeatherState() : FAeroWeatherState();
	Env.AirDensityKgM3 = AeroFlight::AirDensity(HomeAltitudeM + (Start.Z - HomeLocation.Z) / 100.0, Air.AirTemperatureC);
	Env.WindSpeedAt10M = Air.WindSpeedMps;
	// The trace starts 10 cm above the skids; ground effect depends on the height of the rotors.
	Env.HeightAboveGroundM = TraceRangeM(FVector::DownVector, 300.0f) - 0.1 + AeroAirframeData::RotorHubHeightM;
	Env.SupplyFraction = Battery ? Battery->GetSupplyFraction() : 1.0f;
	Env.bHasFloor = FVector::Dist2D(Start, HomeLocation) < 300.0 && Start.Z >= HomeLocation.Z - 1.0;
	Env.FloorZ = HomeLocation.Z / 100.0;

	AeroFlight::FSetpoint Setpoint;
	Setpoint.VelocityMps = AeroFlight::FVec(WorldVelocity.X / 100.0, WorldVelocity.Y / 100.0, WorldVelocity.Z / 100.0);
	Setpoint.YawRateRadS = FMath::DegreesToRadians(YawRateDegPerSec);
	const double SinkBefore = -Flight.Velocity.Z;
	const bool bWasOnFloor = Flight.bOnFloor;
	Flight.Advance(Setpoint, Env, DeltaSeconds);
	if (Flight.bOnFloor && !bWasOnFloor && SinkBefore * 100.0 > CrashSpeed)
	{
		Crash(TEXT("the dock"), static_cast<float>(SinkBefore * 100.0));
	}

	// Sweep the airframe along the path the model took. One slide is enough at 5 cm to 1 m per slice.
	// The shape is the modelled envelope, propellers included, in the attitude the airframe now has.
	const FQuat Attitude(Flight.Attitude.X, Flight.Attitude.Y, Flight.Attitude.Z, Flight.Attitude.W);
	const FVector CentreOfMass(0.0, 0.0, AeroAirframeData::CentreOfMassHeightM * 100.0);
	const FVector Extent(AeroAirframeData::HalfExtentM[0] * 100.0, AeroAirframeData::HalfExtentM[1] * 100.0,
		AeroAirframeData::HalfExtentM[2] * 100.0);
	const FVector Lift = CentreOfMass + Attitude.RotateVector(FVector(0.0, 0.0, Extent.Z) - CentreOfMass);
	const FCollisionShape Shape = FCollisionShape::MakeBox(Extent - FVector(1.0));
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(AeroDroneContact), false, this);
	FVector End(Flight.Position.X * 100.0, Flight.Position.Y * 100.0, Flight.Position.Z * 100.0);
	FHitResult Hit;
	if (!Flight.bOnFloor && GetWorld()->SweepSingleByChannel(Hit, Start + Lift, End + Lift, Attitude, ECC_Visibility, Shape, Params))
	{
		const FVector Normal = Hit.bStartPenetrating ? Hit.Normal : Hit.ImpactNormal;
		const float Impact = static_cast<float>(Flight.ResolveContact(AeroFlight::FVec(Normal.X, Normal.Y, Normal.Z))) * 100.0f;
		if (Impact > CrashSpeed)
		{
			const AActor* Other = Hit.GetActor();
			Crash(Other ? *Other->GetName() : TEXT("terrain"), Impact);
		}
		End = Hit.bStartPenetrating
			? Start + Normal * (Hit.PenetrationDepth + 1.0f)
			: Hit.Location - Lift + Normal * 0.5f;
		Flight.Position = AeroFlight::FVec(End.X / 100.0, End.Y / 100.0, End.Z / 100.0);
	}

	SetActorLocationAndRotation(End + CentreOfMass - Attitude.RotateVector(CentreOfMass), Attitude, false);
	AnimateRotors(DeltaSeconds);
	PhysicsLocation = GetActorLocation();
	CurrentVelocity = FVector(Flight.Velocity.X, Flight.Velocity.Y, Flight.Velocity.Z) * 100.0;
	StabilizeGimbal();
	if (Battery)
	{
		Battery->SetFlightLoadWatts(static_cast<float>(Flight.ElectricalWatts));
	}
}

void AAeroDronePawn::SnapUpright()
{
	const FRotator Current = GetActorRotation();

	if (!FMath::IsNearlyZero(Current.Pitch) || !FMath::IsNearlyZero(Current.Roll))
	{
		UE_LOG(LogAeroSentinel, Log, TEXT("Drone %s snapped upright from pitch %.1f roll %.1f"),
			*GetName(), Current.Pitch, Current.Roll);

		SetActorRotation(FRotator(0.0f, Current.Yaw, 0.0f));
	}
}

void AAeroDronePawn::BuildDefaultPatrolLoop()
{
	PatrolPoints.Reset();

	const float Altitude = HomeLocation.Z + CruiseAltitude;
	PatrolPoints.Add(FVector(HomeLocation.X + PatrolRadius, HomeLocation.Y, Altitude));
	PatrolPoints.Add(FVector(HomeLocation.X + PatrolRadius, HomeLocation.Y + PatrolRadius, Altitude));
	PatrolPoints.Add(FVector(HomeLocation.X, HomeLocation.Y + PatrolRadius, Altitude));
	PatrolPoints.Add(FVector(HomeLocation.X, HomeLocation.Y, Altitude));
	for (FVector& Point : PatrolPoints)
	{
		Point = ClearOfTerrain(Point);
	}

	PatrolIndex = 0;
}
