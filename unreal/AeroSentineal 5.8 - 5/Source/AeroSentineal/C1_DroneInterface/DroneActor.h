
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Components/StaticMeshComponent.h"
#include "MockDrone.h"
#include "DroneActor.generated.h"

UCLASS()
class AEROSENTINEAL_API ADroneActor : public AActor
{
    GENERATED_BODY()

public:
    ADroneActor();

    virtual void BeginPlay() override;
    virtual void Tick(float DeltaTime) override;

    UFUNCTION(BlueprintPure, Category = "Drone|Telemetry")
    FVector GetDronePosition() const;

    UFUNCTION(BlueprintPure, Category = "Drone|Telemetry")
    FVector GetDroneVelocity() const;

    UFUNCTION(BlueprintCallable, Category = "Drone|Movement")
    void FlyTo(FVector NewTargetLocation);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Drone|Movement")
    float MovementSpeed = 100.0f;

    UFUNCTION(BlueprintPure, Category = "Drone|Battery")
    float GetBatteryLevel() const;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Drone|Battery")
    float BatteryDrainPerSecond = 20.0f;

protected:
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Drone")
    TObjectPtr<UStaticMeshComponent> DroneMesh;

    FVector TargetLocation = FVector::ZeroVector;
    bool bIsMoving = false;
    UFUNCTION()
    void HandleDroneHit(
        UPrimitiveComponent* HitComponent,
        AActor* OtherActor,
        UPrimitiveComponent* OtherComp,
        FVector NormalImpulse,
        const FHitResult& Hit
    );

private:
    float CurrentBatteryLevel = 100.0f;

    FMockDrone TestMockDrone;
};
