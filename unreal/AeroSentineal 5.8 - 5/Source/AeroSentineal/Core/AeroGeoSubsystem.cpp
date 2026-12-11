// Copyright AeroSentinel. All Rights Reserved.

#include "Core/AeroGeoSubsystem.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimSettings.h"
#include "GeoReferencingSystem.h"
#include "Kismet/GameplayStatics.h"
#include "World/AeroHighlandLandscape.h"

namespace
{
	FString ProjectedCrsForOrigin(double Latitude, double Longitude)
	{
		if (Latitude >= 84.0)
		{
			return TEXT("EPSG:32661");
		}
		if (Latitude <= -80.0)
		{
			return TEXT("EPSG:32761");
		}

		int32 Zone = FMath::Clamp(FMath::FloorToInt((Longitude + 180.0) / 6.0) + 1, 1, 60);
		if (Latitude >= 56.0 && Latitude < 64.0 && Longitude >= 3.0 && Longitude < 12.0)
		{
			Zone = 32;
		}
		else if (Latitude >= 72.0 && Latitude < 84.0)
		{
			if (Longitude >= 0.0 && Longitude < 9.0) Zone = 31;
			else if (Longitude >= 9.0 && Longitude < 21.0) Zone = 33;
			else if (Longitude >= 21.0 && Longitude < 33.0) Zone = 35;
			else if (Longitude >= 33.0 && Longitude < 42.0) Zone = 37;
		}

		return FString::Printf(TEXT("EPSG:%05d"), (Latitude >= 0.0 ? 32600 : 32700) + Zone);
	}

	bool IsValidGeographicOrigin(const UAeroSimSettings& Settings)
	{
		return FMath::IsFinite(Settings.OriginLatitude)
			&& Settings.OriginLatitude >= -90.0 && Settings.OriginLatitude <= 90.0
			&& FMath::IsFinite(Settings.OriginLongitude)
			&& Settings.OriginLongitude >= -180.0 && Settings.OriginLongitude <= 180.0
			&& FMath::IsFinite(Settings.OriginAltitude);
	}
}

void UAeroGeoSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	// Deliberately no actor lookup here: world subsystems initialise BEFORE the level's actors do,
	// so a check at this point would always fail and log a misleading warning. ResolveGeoSystem()
	// is lazy and retries on every call; OnWorldBeginPlay() reports a genuine absence.
}

void UAeroGeoSubsystem::OnWorldBeginPlay(UWorld& InWorld)
{
	Super::OnWorldBeginPlay(InWorld);

	AGeoReferencingSystem* Geo = ResolveGeoSystem();
	if (!Geo)
	{
		UE_LOG(LogAeroSentinel, Warning,
			TEXT("No GeoReferencingSystem actor in this world - geographic conversion is unavailable. "
				 "Add one to the level to produce WGS84 dataset records."));
	}

	const UAeroSimSettings* Settings = GetDefault<UAeroSimSettings>();
	if (!InWorld.IsGameWorld())
	{
		return;
	}

	if (Settings->bUseConfiguredGeographicOrigin && Geo)
	{
		if (!IsValidGeographicOrigin(*Settings))
		{
			UE_LOG(LogAeroSentinel, Error,
				TEXT("Invalid geographic origin: latitude must be [-90, 90], longitude [-180, 180], and altitude finite."));
		}
		else
		{
			Geo->ProjectedCRS = ProjectedCrsForOrigin(Settings->OriginLatitude, Settings->OriginLongitude);
			Geo->bOriginLocationInProjectedCRS = false;
			Geo->OriginLatitude = Settings->OriginLatitude;
			Geo->OriginLongitude = Settings->OriginLongitude;
			Geo->OriginAltitude = Settings->OriginAltitude;
			Geo->ApplySettings();
			UE_LOG(LogAeroSentinel, Log,
				TEXT("Configured geographic origin %.5f, %.5f, %.0f m using %s."),
				Geo->OriginLatitude, Geo->OriginLongitude, Geo->OriginAltitude, *Geo->ProjectedCRS);
		}
	}

	if (Settings->bDarjeelingHighlands
		&& UGameplayStatics::GetCurrentLevelName(&InWorld) == TEXT("L_AeroValley"))
	{
		Highlands = InWorld.SpawnActor<AAeroHighlandLandscape>();
	}
}

bool UAeroGeoSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	// Editor is included so level-authoring tools (zone volumes, docking pad placement) can preview
	// coordinates without entering PIE.
	return WorldType == EWorldType::Game
		|| WorldType == EWorldType::PIE
		|| WorldType == EWorldType::GamePreview
		|| WorldType == EWorldType::Editor;
}

AGeoReferencingSystem* UAeroGeoSubsystem::ResolveGeoSystem() const
{
	if (CachedGeoSystem.IsValid())
	{
		return CachedGeoSystem.Get();
	}

	AGeoReferencingSystem* Resolved = AGeoReferencingSystem::GetGeoReferencingSystem(GetWorld());
	CachedGeoSystem = Resolved;
	return Resolved;
}

bool UAeroGeoSubsystem::IsGeoReferenceReady() const
{
	return ResolveGeoSystem() != nullptr;
}

bool UAeroGeoSubsystem::EngineToGeographic(const FVector& EngineLocation, FGeographicCoordinates& OutGeo) const
{
	AGeoReferencingSystem* GeoSystem = ResolveGeoSystem();
	if (GeoSystem == nullptr)
	{
		OutGeo = FGeographicCoordinates();
		return false;
	}

	GeoSystem->EngineToGeographic(EngineLocation, OutGeo);
	return true;
}

bool UAeroGeoSubsystem::GeographicToEngine(const FGeographicCoordinates& Geo, FVector& OutEngineLocation) const
{
	AGeoReferencingSystem* GeoSystem = ResolveGeoSystem();
	if (GeoSystem == nullptr)
	{
		OutEngineLocation = FVector::ZeroVector;
		return false;
	}

	GeoSystem->GeographicToEngine(Geo, OutEngineLocation);
	return true;
}

bool UAeroGeoSubsystem::GetGeoPose(const FVector& EngineLocation, const FRotator& EngineRotation, FAeroGeoPose& OutPose) const
{
	FGeographicCoordinates Geo;
	if (!EngineToGeographic(EngineLocation, Geo))
	{
		OutPose = FAeroGeoPose();
		return false;
	}

	OutPose.Latitude = Geo.Latitude;
	OutPose.Longitude = Geo.Longitude;
	OutPose.AltitudeMeters = Geo.Altitude;
	OutPose.EngineLocation = EngineLocation;
	OutPose.EngineRotation = EngineRotation;
	return true;
}

FString UAeroGeoSubsystem::FormatGeoCoordinate(const FGeographicCoordinates& Geo) const
{
	return FString::Printf(TEXT("%.7f, %.7f, %.2fm"), Geo.Latitude, Geo.Longitude, Geo.Altitude);
}
