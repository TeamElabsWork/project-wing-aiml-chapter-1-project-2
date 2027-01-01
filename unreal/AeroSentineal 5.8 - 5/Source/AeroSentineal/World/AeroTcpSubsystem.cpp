
#include "World/AeroTcpSubsystem.h"
#include "C1_DroneInterface/AeroTcpServer.h"

#include "Drone/AeroDronePawn.h"
#include "Drone/AeroBatteryComponent.h"
#include "Core/AeroGeoSubsystem.h"

#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

// ------------------------------------------------------------
// Find the active drone
// ------------------------------------------------------------

AAeroDronePawn* UAeroTcpSubsystem::FindDrone() const
{
    UWorld* World = GetWorld();

    if (World == nullptr)
    {
        return nullptr;
    }

    // Prefer the drone possessed by the player.
    APlayerController* PlayerController =
        World->GetFirstPlayerController();

    if (PlayerController != nullptr)
    {
        AAeroDronePawn* PlayerDrone =
            Cast<AAeroDronePawn>(PlayerController->GetPawn());

        if (PlayerDrone != nullptr)
        {
            return PlayerDrone;
        }
    }

    return AAeroDronePawn::FindPrimary(World);
}

// ------------------------------------------------------------
// Initialize TCP subsystem
// ------------------------------------------------------------

void UAeroTcpSubsystem::Initialize(
    FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);

    UE_LOG(LogTemp, Warning,
        TEXT("AeroTcpSubsystem Initialize() CALLED"));

    TcpServer = new FAeroTcpServer();

    if (!TcpServer->StartServer(ServerPort))
    {
        UE_LOG(LogTemp, Error,
            TEXT("Failed to start Aero TCP server."));

        delete TcpServer;
        TcpServer = nullptr;
        return;
    }

    UE_LOG(LogTemp, Warning,
        TEXT("Aero TCP subsystem started on port %d."),
        ServerPort);

    // Register request processing on Unreal's game thread.
    RequestTickerHandle =
        FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateUObject(
                this,
                &UAeroTcpSubsystem::ProcessPendingRequests),
            0.01f);

    UE_LOG(LogTemp, Warning,
        TEXT("Aero TCP ticker registered. Handle valid: %s"),
        RequestTickerHandle.IsValid()
        ? TEXT("YES")
        : TEXT("NO"));
}

// ------------------------------------------------------------
// Process incoming TCP requests
// ------------------------------------------------------------

bool UAeroTcpSubsystem::ProcessPendingRequests(float DeltaTime)
{
    static int32 TickerDebugCount = 0;

    if (++TickerDebugCount % 300 == 0)
    {
        UE_LOG(LogTemp, Warning,
            TEXT("Aero TCP request ticker is running."));
    }

    if (TcpServer == nullptr)
    {
        return true;
    }
    UpdateNavigation(DeltaTime);

    FString Request;
    int32 ProcessedCount = 0;

    // Process a maximum of 32 requests per ticker callback.
    while (ProcessedCount < 32 &&
        TcpServer->GetNextRequest(Request))
    {
        ProcessedCount++;

        UE_LOG(LogTemp, Warning,
            TEXT("AeroTcpSubsystem received request: %s"),
            *Request);

        // Parse incoming JSON.
        TSharedPtr<FJsonObject> RequestObject;

        TSharedRef<TJsonReader<>> Reader =
            TJsonReaderFactory<>::Create(Request);

        const bool bValidJson =
            FJsonSerializer::Deserialize(
                Reader,
                RequestObject)
            && RequestObject.IsValid();

        TSharedPtr<FJsonObject> ResponseObject =
            MakeShared<FJsonObject>();

        // Read request ID.
        double RequestId = 0.0;

        const bool bHasRequestId =
            bValidJson &&
            RequestObject->TryGetNumberField(
                TEXT("id"),
                RequestId);

        if (bHasRequestId)
        {
            ResponseObject->SetNumberField(
                TEXT("id"),
                RequestId);
        }
        else
        {
            ResponseObject->SetField(
                TEXT("id"),
                MakeShared<FJsonValueNull>());
        }

        // Read command.
        FString Command;

        const bool bHasCommand =
            bValidJson &&
            RequestObject->TryGetStringField(
                TEXT("cmd"),
                Command);

        if (!bValidJson || !bHasRequestId || !bHasCommand)
        {
            ResponseObject->SetBoolField(
                TEXT("ok"),
                false);

            ResponseObject->SetStringField(
                TEXT("error"),
                TEXT("Invalid request format."));
        }
        else if (Command == TEXT("ping"))
        {
            // TCP connectivity test.
            TSharedPtr<FJsonObject> ResultObject =
                MakeShared<FJsonObject>();

            ResultObject->SetStringField(
                TEXT("message"),
                TEXT("pong"));

            ResponseObject->SetBoolField(
                TEXT("ok"),
                true);

            ResponseObject->SetObjectField(
                TEXT("result"),
                ResultObject);

            UE_LOG(LogTemp, Warning,
                TEXT("TCP ping request processed."));
        }
        else if (Command == TEXT("get_state"))
        {
            AAeroDronePawn* Drone = FindDrone();

            if (Drone == nullptr)
            {
                ResponseObject->SetBoolField(
                    TEXT("ok"), false);

                ResponseObject->SetStringField(
                    TEXT("error"),
                    TEXT("No AeroDronePawn found in the world."));
            }
            else
            {
                UWorld* World = GetWorld();

                UAeroGeoSubsystem* GeoSubsystem =
                    World
                    ? World->GetSubsystem<UAeroGeoSubsystem>()
                    : nullptr;

                FGeographicCoordinates GeoCoordinates;

                const bool bGeoAvailable =
                    GeoSubsystem != nullptr &&
                    GeoSubsystem->EngineToGeographic(
                        Drone->GetActorLocation(),
                        GeoCoordinates);

                if (!bGeoAvailable)
                {
                    ResponseObject->SetBoolField(
                        TEXT("ok"), false);

                    ResponseObject->SetStringField(
                        TEXT("error"),
                        TEXT("Georeferencing system is unavailable."));
                }
                else if (Drone->GetBattery() == nullptr)
                {
                    ResponseObject->SetBoolField(
                        TEXT("ok"), false);

                    ResponseObject->SetStringField(
                        TEXT("error"),
                        TEXT("Drone battery component is unavailable."));
                }
                else
                {
                    // Build the geographical position.
                    TSharedPtr<FJsonObject> PositionObject =
                        MakeShared<FJsonObject>();

                    PositionObject->SetNumberField(
                        TEXT("lat"),
                        GeoCoordinates.Latitude);

                    PositionObject->SetNumberField(
                        TEXT("lon"),
                        GeoCoordinates.Longitude);

                    // Altitude above the drone's home/dock position.
                    // Unreal uses centimetres; Python expects metres.
                    const double AltitudeAGL =
                        (Drone->GetActorLocation().Z -
                            Drone->GetHomeLocation().Z) / 100.0;

                    PositionObject->SetNumberField(
                        TEXT("alt_m"),
                        AltitudeAGL);

                    // Convert Unreal drone state to Python DroneMode.
                    FString DroneMode;

                    switch (Drone->GetDroneState())
                    {
                    case EAeroDroneState::Docked:
                    case EAeroDroneState::Charging:
                        DroneMode = TEXT("docked");
                        break;

                    case EAeroDroneState::TakingOff:
                    case EAeroDroneState::Ascending:
                    case EAeroDroneState::Patrolling:
                    case EAeroDroneState::Investigating:
                    case EAeroDroneState::Returning:
                    case EAeroDroneState::Landing:
                    case EAeroDroneState::Idle:
                        DroneMode = TEXT("flying");
                        break;

                    default:
                        DroneMode = TEXT("error");
                        break;
                    }

                    // Battery fraction (0..1) -> percentage (0..100).
                    const double BatteryPercentage =
                        Drone->GetBattery()->GetStateOfChargeFraction()
                        * 100.0;

                    // Build DroneState response.
                    TSharedPtr<FJsonObject> ResultObject =
                        MakeShared<FJsonObject>();

                    ResultObject->SetObjectField(
                        TEXT("position"),
                        PositionObject);

                    ResultObject->SetNumberField(
                        TEXT("battery_pct"),
                        BatteryPercentage);

                    ResultObject->SetStringField(
                        TEXT("mode"),
                        DroneMode);

                    ResultObject->SetStringField(
                        TEXT("timestamp"),
                        FDateTime::UtcNow().ToIso8601());

                    ResponseObject->SetBoolField(
                        TEXT("ok"),
                        true);

                    ResponseObject->SetObjectField(
                        TEXT("result"),
                        ResultObject);

                    UE_LOG(LogTemp, Warning,
                        TEXT("TCP get_state processed. Mode: %s, Battery: %.1f%%"),
                        *DroneMode,
                        BatteryPercentage);
                }
            }
        }
        else if (Command == TEXT("fly_to"))
        {
            AAeroDronePawn* Drone = FindDrone();

            const TSharedPtr<FJsonValue>* ArgsValue =
                RequestObject->Values.Find(TEXT("args"));

            TSharedPtr<FJsonObject> ArgsObject =
                (ArgsValue && (*ArgsValue)->Type == EJson::Object)
                ? (*ArgsValue)->AsObject()
                : nullptr;

            double Latitude = 0.0;
            double Longitude = 0.0;
            double AltitudeMeters = 0.0;
            double SpeedMps = 10.0;

            const bool bValidArgs =
                ArgsObject.IsValid() &&
                ArgsObject->TryGetNumberField(TEXT("lat"), Latitude) &&
                ArgsObject->TryGetNumberField(TEXT("lon"), Longitude) &&
                ArgsObject->TryGetNumberField(TEXT("alt_m"), AltitudeMeters);

            if (ArgsObject.IsValid())
            {
                ArgsObject->TryGetNumberField(TEXT("speed_mps"), SpeedMps);
            }

            if (Drone == nullptr)
            {
                ResponseObject->SetBoolField(TEXT("ok"), false);
                ResponseObject->SetStringField(
                    TEXT("error"),
                    TEXT("No AeroDronePawn found in the world."));
            }
            else if (!bValidArgs ||
                !FMath::IsFinite(Latitude) ||
                !FMath::IsFinite(Longitude) ||
                !FMath::IsFinite(AltitudeMeters) ||
                !FMath::IsFinite(SpeedMps) ||
                Latitude < -90.0 || Latitude > 90.0 ||
                Longitude < -180.0 || Longitude > 180.0 ||
                AltitudeMeters < 0.0 ||
                SpeedMps <= 0.0)
            {
                ResponseObject->SetBoolField(TEXT("ok"), false);
                ResponseObject->SetStringField(
                    TEXT("error"),
                    TEXT("Invalid fly_to arguments."));
            }
            else if (
                Drone->GetDroneState() != EAeroDroneState::Patrolling &&
                Drone->GetDroneState() != EAeroDroneState::Investigating)
            {
                ResponseObject->SetBoolField(TEXT("ok"), false);
                ResponseObject->SetStringField(
                    TEXT("error"),
                    TEXT("Drone must already be airborne to accept fly_to."));
            }
            else
            {
                UWorld* World = GetWorld();

                UAeroGeoSubsystem* GeoSubsystem =
                    World ? World->GetSubsystem<UAeroGeoSubsystem>() : nullptr;

                FGeographicCoordinates CurrentGeo;
                FVector TargetLocation = FVector::ZeroVector;

                const bool bGeoReady =
                    GeoSubsystem != nullptr &&
                    GeoSubsystem->EngineToGeographic(
                        Drone->GetActorLocation(), CurrentGeo);

                if (!bGeoReady)
                {
                    ResponseObject->SetBoolField(TEXT("ok"), false);
                    ResponseObject->SetStringField(
                        TEXT("error"),
                        TEXT("Georeferencing system is unavailable."));
                }
                else
                {
                    // Preserve the current geographic altitude for horizontal conversion.
                    FGeographicCoordinates TargetGeo(
                        Longitude,
                        Latitude,
                        CurrentGeo.Altitude);

                    const bool bConverted =
                        GeoSubsystem->GeographicToEngine(
                            TargetGeo, TargetLocation);

                    if (!bConverted)
                    {
                        ResponseObject->SetBoolField(TEXT("ok"), false);
                        ResponseObject->SetStringField(
                            TEXT("error"),
                            TEXT("Could not convert destination coordinates."));
                    }
                    else
                    {
                        // TEMPORARY PROTOTYPE CONVENTION:
                        // altitude is relative to the drone's home/dock position.
                        TargetLocation.Z =
                            Drone->GetHomeLocation().Z +
                            static_cast<float>(AltitudeMeters * 100.0);
                        Drone->SetExternalControlActive(true);
                        NavigationTarget = TargetLocation;
                        NavigationSpeed = static_cast<float>(
                            FMath::Min(SpeedMps * 100.0, 3000.0));
                        bNavigationHolding = false;
                        bIsNavigating = true;

                        TSharedPtr<FJsonObject> ResultObject =
                            MakeShared<FJsonObject>();

                        ResultObject->SetStringField(
                            TEXT("message"),
                            TEXT("Navigation target accepted."));

                        ResponseObject->SetBoolField(TEXT("ok"), true);
                        ResponseObject->SetObjectField(
                            TEXT("result"), ResultObject);
                    }
                }
            }
        }
    else if (Command == TEXT("dock"))
    {
        bIsNavigating = false;
        bNavigationHolding = false;

        AAeroDronePawn* Drone = FindDrone();

        if (Drone == nullptr)
        {
            ResponseObject->SetBoolField(TEXT("ok"), false);
            ResponseObject->SetStringField(
                TEXT("error"),
                TEXT("No AeroDronePawn found in the world."));
        }
        else
        {
            Drone->ClearFlightCommand();

            if (Drone->IsExternalControlActive())
            {
                Drone->SetExternalControlActive(false);
            }

            Drone->RequestReturn();

            TSharedPtr<FJsonObject> ResultObject =
                MakeShared<FJsonObject>();

            ResultObject->SetStringField(
                TEXT("message"),
                TEXT("Return-to-dock requested."));

            ResponseObject->SetBoolField(TEXT("ok"), true);
            ResponseObject->SetObjectField(
                TEXT("result"), ResultObject);
        }
}
else if (Command == TEXT("battery_level"))
{
    AAeroDronePawn* Drone = FindDrone();

    if (Drone == nullptr)
    {
        ResponseObject->SetBoolField(
            TEXT("ok"), false);

        ResponseObject->SetStringField(
            TEXT("error"),
            TEXT("No AeroDronePawn found in the world."));
    }
    else if (Drone->GetBattery() == nullptr)
    {
        ResponseObject->SetBoolField(
            TEXT("ok"), false);

        ResponseObject->SetStringField(
            TEXT("error"),
            TEXT("Drone battery component is unavailable."));
    }
    else
    {
        const double BatteryPercentage =
            Drone->GetBattery()->GetStateOfChargeFraction() * 100.0;

        TSharedPtr<FJsonObject> ResultObject =
            MakeShared<FJsonObject>();

        ResultObject->SetNumberField(
            TEXT("battery_pct"),
            BatteryPercentage);

        ResponseObject->SetBoolField(
            TEXT("ok"), true);

        ResponseObject->SetObjectField(
            TEXT("result"),
            ResultObject);

        UE_LOG(LogTemp, Warning,
            TEXT("TCP battery_level processed: %.2f%%"),
            BatteryPercentage);
    }
}
        else
        {
            ResponseObject->SetBoolField(
                TEXT("ok"),
                false);

            ResponseObject->SetStringField(
                TEXT("error"),
                FString::Printf(
                    TEXT("Unsupported command: %s"),
                    *Command));
        }

        // Serialize response into one JSON line.
        FString ResponseJson;

        TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> Writer =
            TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&ResponseJson);

        FJsonSerializer::Serialize(
            ResponseObject.ToSharedRef(),
            Writer);

        ResponseJson += TEXT("\n");

        // Send response through the TCP worker.
        TcpServer->QueueResponse(ResponseJson);
    }

    return true;
}

// ------------------------------------------------------------
// Deinitialize TCP subsystem
// ------------------------------------------------------------

void UAeroTcpSubsystem::Deinitialize()
{
    // Remove ticker before destroying the subsystem.
    if (RequestTickerHandle.IsValid())
    {
        FTSTicker::GetCoreTicker().RemoveTicker(
            RequestTickerHandle);

        RequestTickerHandle.Reset();
    }

    // Stop and destroy TCP server.
    if (TcpServer != nullptr)
    {
        delete TcpServer;
        TcpServer = nullptr;
    }

    Super::Deinitialize();

    UE_LOG(LogTemp, Warning,
        TEXT("AeroTcpSubsystem Deinitialize() CALLED"));
}
// ------------------------------------------------------------
// Navigate the drone towards the active TCP destination
// ------------------------------------------------------------

void UAeroTcpSubsystem::UpdateNavigation(float DeltaTime)
{
    if (!bIsNavigating && !bNavigationHolding)
    {
        return;
    }

    AAeroDronePawn* Drone = FindDrone();

    if (!IsValid(Drone))
    {
        bIsNavigating = false;
        return;
    }

    // Only navigate when the drone is already airborne.
    const EAeroDroneState State = Drone->GetDroneState();

    if (State != EAeroDroneState::Patrolling &&
        State != EAeroDroneState::Investigating)
    {
        bIsNavigating = false;
        bNavigationHolding = false;
        Drone->ClearFlightCommand();

        UE_LOG(LogTemp, Warning,
            TEXT("Navigation stopped: drone is not in an active flight state."));

        return;
    }
    if (bNavigationHolding)
    {
        Drone->ApplyFlightCommand(FVector::ZeroVector, 0.0f);
        return;
    }

    const FVector CurrentLocation = Drone->GetActorLocation();
    const FVector ToTarget = NavigationTarget - CurrentLocation;

    const float Distance = ToTarget.Size();
    UE_LOG(LogTemp, Warning,
        TEXT("C1 Navigation | Current: %s | Target: %s | Distance: %.2f cm"),
        *CurrentLocation.ToCompactString(),
        *NavigationTarget.ToCompactString(),
        Distance);

    // Hold position when the destination is reached.
    if (Distance <= Drone->ArrivalRadius)
    {
        Drone->ApplyFlightCommand(FVector::ZeroVector, 0.0f);
        bIsNavigating = false;
        bNavigationHolding = true;

        UE_LOG(LogTemp, Warning,
            TEXT("Navigation destination reached. Holding position."));

        return;
    }

    // Calculate the desired horizontal heading.
    const FVector HorizontalDirection =
        FVector(ToTarget.X, ToTarget.Y, 0.0f).GetSafeNormal();

    const float DesiredYaw =
        HorizontalDirection.Rotation().Yaw;

    const float CurrentYaw =
        Drone->GetActorRotation().Yaw;

    const float YawError =
        FMath::FindDeltaAngleDegrees(CurrentYaw, DesiredYaw);

    // Turn towards the destination.
    const float YawRate = FMath::Clamp(
        YawError * 2.0f,
        -Drone->TurnRate,
        Drone->TurnRate);

    // Move forward when reasonably aligned with the destination.
    const float Alignment = FMath::Max(
        0.0f,
        FMath::Cos(FMath::DegreesToRadians(YawError)));

    const float ForwardSpeed = NavigationSpeed * Alignment;
    UE_LOG(LogTemp, Warning,
        TEXT("C1 Navigation | YawError: %.2f | Alignment: %.2f | ForwardSpeed: %.2f"),
        YawError, Alignment, ForwardSpeed);

    // Control altitude independently.
    const float VerticalSpeed = FMath::Clamp(
        ToTarget.Z * 0.5f,
        -NavigationSpeed,
        NavigationSpeed);

    const FVector BodyVelocity(
        ForwardSpeed,
        0.0f,
        VerticalSpeed);

    Drone->ApplyFlightCommand(BodyVelocity, YawRate);
}
