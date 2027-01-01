// Copyright AeroSentinel. All Rights Reserved.

#include "World/AeroLivingWorldSubsystem.h"

#include "Components/HierarchicalInstancedStaticMeshComponent.h"
#include "Core/AeroLog.h"
#include "Core/AeroSimClockSubsystem.h"
#include "Core/AeroSimSettings.h"
#include "Drone/AeroDockingStation.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "World/AeroHighlandLandscape.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

namespace
{
	enum ESeason { Monsoon, DrySeason, Winter };

	/** Nearest and farthest a hazard may be from the dock, and how far apart two of them must be, cm. */
	constexpr double NearestCm = 8000.0, FarthestCm = 56000.0, ApartCm = 13000.0;
	constexpr int32 MaxHazards = 5;

	float Excess(float Value, float Threshold)
	{
		return FMath::Clamp((Value - Threshold) / (1.0f - Threshold), 0.0f, 1.0f);
	}
}

double AeroSuitability(EAeroDisasterType Type, const FAeroTerrainCell& Cell)
{
	if (!Cell.bValid) return 0.0;
	switch (Type)
	{
	case EAeroDisasterType::Flood:
		return Cell.Slope < 0.6f ? FMath::Square(FMath::Max(Cell.HollowM - 2.0f, 0.0f)) : 0.0;
	case EAeroDisasterType::ForestFire:
		return Cell.Trees >= 4 && !Cell.bBuilt ? Cell.Trees : 0.0;
	case EAeroDisasterType::Landslide:
	case EAeroDisasterType::Avalanche:
		return Cell.Slope > 0.45f && !Cell.bBuilt ? FMath::Square(static_cast<double>(Cell.Slope)) : 0.0;
	case EAeroDisasterType::StructuralDamage:
		return Cell.bBuilt && Cell.Slope < 0.7f ? 1.0 : 0.0;
	case EAeroDisasterType::StormDamage:
		return Cell.Trees >= 3 ? FMath::Max(1.0f - Cell.HollowM / 10.0f, 0.1f) : 0.0; // ridges catch the wind
	default:
		return 1.0;
	}
}

void FAeroTerrainSurvey::Build(UWorld& World, const FVector& InCentre, const TArray<FAeroTree>& Trees)
{
	Centre = InCentre;
	Cells.Init(FAeroTerrainCell(), Side * Side);
	const double Half = SpacingCm * (Side - 1) / 2.0;
	for (int32 Y = 0; Y < Side; ++Y)
	{
		for (int32 X = 0; X < Side; ++X)
		{
			FAeroTerrainCell& Cell = Cells[Y * Side + X];
			const FVector Position = Centre + FVector(X * SpacingCm - Half, Y * SpacingCm - Half, 0.0);
			FHitResult Hit;
			if (!AAeroHighlandLandscape::TraceTerrain(World, Position, Hit)) continue;
			Cell.bValid = true;
			Cell.Ground = Hit.ImpactPoint;
			// A building within a few metres is met before the ground.
			for (const FVector2D Offset : { FVector2D(0, 0), FVector2D(1100, 0), FVector2D(-1100, 0), FVector2D(0, 1100), FVector2D(0, -1100) })
			{
				FHitResult First;
				const FVector Above = Hit.ImpactPoint + FVector(Offset, 0.0);
				if (World.LineTraceSingleByObjectType(First, Above + FVector(0, 0, 8000), Above - FVector(0, 0, 3000),
					FCollisionObjectQueryParams(ECC_WorldStatic)) && First.GetComponent())
				{
					const auto* Mesh = Cast<UStaticMeshComponent>(First.GetComponent());
					Cell.bBuilt |= Mesh && Mesh->GetStaticMesh() && Mesh->GetStaticMesh()->GetName().Contains(TEXT("Built"));
				}
			}
		}
	}
	for (int32 Y = 0; Y < Side; ++Y)
	{
		for (int32 X = 0; X < Side; ++X)
		{
			FAeroTerrainCell& Cell = Cells[Y * Side + X];
			if (X == 0 || Y == 0 || X == Side - 1 || Y == Side - 1) { Cell.bValid = false; continue; }
			const FVector2D Grade(At(X + 1, Y).Ground.Z - At(X - 1, Y).Ground.Z, At(X, Y + 1).Ground.Z - At(X, Y - 1).Ground.Z);
			Cell.Slope = Grade.Size() / (2.0 * SpacingCm);
			double Sum = 0.0;
			int32 Count = 0;
			for (int32 DY = -2; DY <= 2; ++DY)
			{
				for (int32 DX = -2; DX <= 2; ++DX)
				{
					const int32 NX = X + DX, NY = Y + DY;
					if ((!DX && !DY) || NX < 0 || NY < 0 || NX >= Side || NY >= Side) continue;
					Sum += At(NX, NY).Ground.Z;
					++Count;
				}
			}
			Cell.HollowM = (Sum / FMath::Max(Count, 1) - Cell.Ground.Z) / 100.0;
		}
	}
	for (const FAeroTree& Tree : Trees)
	{
		const FVector Local = Tree.Location - Centre;
		const int32 X = FMath::RoundToInt((Local.X + Half) / SpacingCm), Y = FMath::RoundToInt((Local.Y + Half) / SpacingCm);
		if (X >= 0 && Y >= 0 && X < Side && Y < Side) ++Cells[Y * Side + X].Trees;
	}
}

const FAeroWeatherLeg& FAeroWorldPlan::LegAt(double Time) const
{
	int32 Index = Legs.Num() - 1;
	while (Index > 0 && Legs[Index].Start > Time) --Index;
	return Legs[Index];
}

FAeroWeatherState FAeroWorldPlan::WeatherAt(double Time) const
{
	const FAeroWeatherLeg& Leg = LegAt(Time);
	const int32 Index = static_cast<int32>(&Leg - Legs.GetData());
	const FAeroWeatherState& A = Legs[FMath::Max(Index - 1, 0)].State;
	const FAeroWeatherState& B = Leg.State;
	const float Alpha = FMath::SmoothStep(0.0, 1.0, FMath::Clamp((Time - Leg.Start) / FMath::Max(Leg.BlendSeconds, 0.1), 0.0, 1.0));
	FAeroWeatherState Out = AeroBlendWeather(A, B, Alpha);

	// Showers and squalls come in pulses, and the wind is never steady for long.
	const double Phase = Seed % 1000;
	const float Pulse = 0.5f + 0.5f * FMath::PerlinNoise1D(Phase + Time / 23.0);
	Out.PrecipitationMmPerHour *= 0.65f + 0.7f * Pulse;
	Out.WindSpeedMps *= 0.85f + 0.3f * (0.5f + 0.5f * FMath::PerlinNoise1D(Phase + 77.3 + Time / 31.0));
	Out.WindSpeedMps = FMath::Min(Out.WindSpeedMps, 10.0f); // the drone must be able to fly in it
	// Warmest in the early afternoon.
	Out.AirTemperatureC += 3.0f * (1.0f - Out.CloudCoverage * 0.6f) * FMath::Cos((HourAt(Time) - 14.0) / 24.0 * UE_DOUBLE_TWO_PI);
	return Out;
}

FAeroGroundState FAeroWorldPlan::GroundAt(double Time) const
{
	return Ground.IsEmpty() ? FAeroGroundState() : Ground[FMath::Clamp(FMath::FloorToInt32(Time), 0, Ground.Num() - 1)];
}

FAeroWeatherState AeroBlendWeather(const FAeroWeatherState& A, const FAeroWeatherState& B, float Alpha)
{
	FAeroWeatherState Out;
	Out.SunIntensity = FMath::Lerp(A.SunIntensity, B.SunIntensity, Alpha);
	Out.SkyLightIntensity = FMath::Lerp(A.SkyLightIntensity, B.SkyLightIntensity, Alpha);
	Out.FogDensity = FMath::Lerp(A.FogDensity, B.FogDensity, Alpha);
	Out.FogHeightFalloff = FMath::Lerp(A.FogHeightFalloff, B.FogHeightFalloff, Alpha);
	Out.FogColor = FMath::Lerp(A.FogColor, B.FogColor, Alpha);
	Out.CloudCoverage = FMath::Lerp(A.CloudCoverage, B.CloudCoverage, Alpha);
	Out.PrecipitationMmPerHour = FMath::Lerp(A.PrecipitationMmPerHour, B.PrecipitationMmPerHour, Alpha);
	Out.WindSpeedMps = FMath::Lerp(A.WindSpeedMps, B.WindSpeedMps, Alpha);
	Out.AirTemperatureC = FMath::Lerp(A.AirTemperatureC, B.AirTemperatureC, Alpha);
	Out.VisibilityMeters = FMath::Lerp(A.VisibilityMeters, B.VisibilityMeters, Alpha);
	return Out;
}

FAeroWorldPlan FAeroWorldPlan::Make(int32 InSeed, double InHorizon, const FAeroTerrainSurvey& Survey, const FAeroWorldPlan* Previous)
{
	FRandomStream Random(HashCombineFast(GetTypeHash(InSeed), 0x5EA50A11u));
	FAeroWorldPlan Plan;
	Plan.Seed = InSeed;
	Plan.Horizon = FMath::Max(InHorizon, 60.0);
	Plan.HoursPerSecond = 6.0 / Plan.Horizon;
	FAeroGroundState State;
	if (Previous)
	{
		Plan.Season = Previous->Season;
		Plan.StartHour = Previous->HourAt(Previous->Horizon);
		Plan.WindHeading = Previous->WindHeading;
		State = Previous->GroundAt(Previous->Horizon);
	}
	else
	{
		const float Pick = Random.FRand();
		Plan.Season = Pick < 0.45f ? Monsoon : Pick < 0.8f ? DrySeason : Winter;
		Plan.StartHour = Random.FRandRange(7.0f, 12.0f);
		Plan.WindHeading = Random.FRandRange(-UE_PI, UE_PI);
		State.Soil = Plan.Season == Monsoon ? Random.FRandRange(0.35f, 0.65f) : Random.FRandRange(0.05f, 0.3f);
		State.Fuel = Plan.Season == DrySeason ? Random.FRandRange(0.5f, 0.85f) : Random.FRandRange(0.05f, 0.3f);
		State.Snow = Plan.Season == Winter ? Random.FRandRange(0.15f, 0.55f) : 0.0f;
		State.River = Plan.Season == Monsoon ? Random.FRandRange(0.1f, 0.5f) : 0.1f;
	}
	const float SeasonTemperature = Plan.Season == Winter ? Random.FRandRange(-6.0f, -1.0f)
		: Plan.Season == DrySeason ? Random.FRandRange(22.0f, 29.0f) : Random.FRandRange(16.0f, 22.0f);

	// ---- weather: each spell makes some followers likelier than others
	struct FLook { EAeroWeatherPreset Preset; float Sun, Sky, Fog, Falloff; FLinearColor FogColour; float Cloud, RainMin, RainMax, WindMin, WindMax, Warmth, Visibility; };
	static const FLook Looks[] = {
		{ EAeroWeatherPreset::Clear,        10.0f, 1.00f, 0.008f, 0.25f, FLinearColor(0.35f, 0.42f, 0.50f), 0.05f,  0,  0, 1.0f, 5.0f,  2, 25000 },
		{ EAeroWeatherPreset::PartlyCloudy,  7.0f, 1.00f, 0.010f, 0.25f, FLinearColor(0.40f, 0.46f, 0.53f), 0.35f,  0,  0, 2.0f, 6.0f,  1, 22000 },
		{ EAeroWeatherPreset::Overcast,      1.8f, 1.90f, 0.015f, 0.22f, FLinearColor(0.46f, 0.50f, 0.55f), 0.80f,  0,  0, 3.0f, 7.0f, -1, 14000 },
		{ EAeroWeatherPreset::Rain,          1.4f, 1.70f, 0.030f, 0.20f, FLinearColor(0.44f, 0.50f, 0.56f), 0.95f,  5, 14, 3.0f, 7.5f, -3,  6000 },
		{ EAeroWeatherPreset::Storm,         1.0f, 1.45f, 0.045f, 0.18f, FLinearColor(0.39f, 0.45f, 0.52f), 1.00f, 20, 42, 6.5f, 9.5f, -4,  2500 },
		{ EAeroWeatherPreset::Fog,           1.8f, 1.50f, 0.080f, 0.40f, FLinearColor(0.62f, 0.65f, 0.68f), 0.50f,  0,  0, 0.3f, 1.8f, -3,   500 },
		{ EAeroWeatherPreset::Snow,          1.8f, 1.70f, 0.025f, 0.22f, FLinearColor(0.58f, 0.62f, 0.68f), 0.95f,  4, 12, 2.0f, 8.0f, -1,  4000 } };
	static const float Climate[3][7] = {	// monsoon, dry season, winter
		{ 1.0f, 2.0f, 3.0f, 4.0f, 3.0f, 1.0f, 0.0f },
		{ 4.0f, 3.0f, 1.0f, 0.5f, 1.2f, 0.3f, 0.0f },
		{ 2.0f, 2.0f, 2.0f, 0.0f, 0.0f, 0.8f, 5.0f } };
	static const float Follows[7][7] = {	// from row to column
		{ 0.0f, 3.0f, 0.6f, 0.05f, 0.1f, 0.6f, 0.2f },
		{ 1.5f, 0.0f, 2.0f, 0.4f, 0.6f, 0.5f, 0.5f },
		{ 0.3f, 1.0f, 0.0f, 2.5f, 1.5f, 1.0f, 2.0f },
		{ 0.2f, 0.7f, 1.0f, 0.0f, 3.0f, 1.0f, 0.0f },
		{ 0.4f, 1.0f, 1.2f, 2.5f, 0.0f, 0.4f, 0.0f },
		{ 1.0f, 1.0f, 1.0f, 0.6f, 0.3f, 0.0f, 0.8f },
		{ 0.6f, 0.8f, 1.2f, 0.0f, 0.0f, 0.6f, 0.0f } };
	int32 Look = INDEX_NONE;
	if (Previous)
	{
		const EAeroWeatherPreset Last = Previous->LegAt(Previous->Horizon).Preset;
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Looks); ++Index) if (Looks[Index].Preset == Last) Look = Index;
		// Start from where the last stretch left off, so the sky does not jump.
		FAeroWeatherLeg Leg = Previous->LegAt(Previous->Horizon);
		Leg.Start = 0.0;
		Plan.Legs.Add(Leg);
	}
	for (double Time = Previous ? 0.08 * Plan.Horizon : 0.0; Time < Plan.Horizon;)
	{
		float Weights[7], Total = 0.0f;
		for (int32 Index = 0; Index < 7; ++Index)
		{
			Weights[Index] = Climate[Plan.Season][Index] * (Look == INDEX_NONE ? 1.0f : Follows[Look][Index]);
			Total += Weights[Index];
		}
		float Pick = Random.FRand() * Total;
		int32 Next = 0;
		while (Next < 6 && (Pick -= Weights[Next]) > 0.0f) ++Next;
		while (Weights[Next] <= 0.0f) --Next;
		Look = Next;
		const FLook& Chosen = Looks[Look];
		FAeroWeatherLeg Leg;
		Leg.Start = Time;
		Leg.BlendSeconds = Plan.Horizon * Random.FRandRange(0.03f, 0.07f);
		Leg.Preset = Chosen.Preset;
		Leg.bThunder = Chosen.Preset == EAeroWeatherPreset::Storm;
		FAeroWeatherState& S = Leg.State;
		S.SunIntensity = Chosen.Sun;
		S.SkyLightIntensity = Chosen.Sky;
		S.FogDensity = Chosen.Fog;
		S.FogHeightFalloff = Chosen.Falloff;
		S.FogColor = Chosen.FogColour;
		S.CloudCoverage = Chosen.Cloud;
		S.PrecipitationMmPerHour = Random.FRandRange(Chosen.RainMin, Chosen.RainMax);
		S.WindSpeedMps = Random.FRandRange(Chosen.WindMin, Chosen.WindMax);
		S.AirTemperatureC = SeasonTemperature + Chosen.Warmth;
		S.VisibilityMeters = Chosen.Visibility;
		if (Plan.Season == DrySeason)
		{
			if (Leg.bThunder) S.PrecipitationMmPerHour *= 0.12f; // dry thunderstorm: most rain evaporates on the way
			else if (Look < 2 && Random.FRand() < 0.5f) S.WindSpeedMps = Random.FRandRange(6.5f, 9.5f); // hot, dry wind
		}
		Plan.Legs.Add(Leg);
		Time += Plan.Horizon / 6.0 * Random.FRandRange(0.6f, 1.5f);
	}

	// ---- places
	auto IsFree = [&Plan, &Survey, Previous](const FVector& Where)
	{
		const double Home = FVector::Dist2D(Where, Survey.Centre);
		if (Home < NearestCm || Home > FarthestCm) return false;
		for (const FAeroPlannedHazard& Other : Plan.Hazards) if (FVector::Dist2D(Where, Other.Origin) < ApartCm) return false;
		if (Previous) for (const FAeroPlannedHazard& Other : Previous->Hazards) if (FVector::Dist2D(Where, Other.Origin) < ApartCm) return false;
		return true;
	};
	auto Place = [&](EAeroDisasterType Type, double When, float Severity, const FString& Cause, const FVector* Near = nullptr, double Within = 0.0)
	{
		int32 Same = 0;
		for (const FAeroPlannedHazard& Other : Plan.Hazards) Same += Other.Type == Type;
		if (Plan.Hazards.Num() >= MaxHazards || Same >= (Type == EAeroDisasterType::Landslide ? 2 : 1)) return false;
		TArray<double> UpTo;
		double Total = 0.0;
		for (const FAeroTerrainCell& Cell : Survey.Cells)
		{
			const bool bNear = !Near || FVector::Dist2D(Cell.Ground, *Near) < Within;
			// Damage caused by another event belongs next to it, so only its distance to home is checked.
			const double Home = FVector::Dist2D(Cell.Ground, Survey.Centre);
			const bool bFree = Near ? Home > NearestCm && Home < FarthestCm : IsFree(Cell.Ground);
			Total += bNear && bFree ? AeroSuitability(Type, Cell) : 0.0;
			UpTo.Add(Total);
		}
		const double Pick = Random.FRand() * Total;
		if (Total <= 0.0) return false;
		const int32 Index = UpTo.IndexOfByPredicate([Pick](double Value) { return Value > Pick; });
		if (Index == INDEX_NONE) return false;
		const FVector Jitter(Random.FRandRange(-1200.0f, 1200.0f), Random.FRandRange(-1200.0f, 1200.0f), 0.0);
		Plan.Hazards.Add({ Type, Survey.Cells[Index].Ground + Jitter, When, FMath::Clamp(Severity, 0.55f, 1.0f), Cause });
		return true;
	};

	// ---- the ground responds to the weather, and hazards follow from the ground
	const float FloodAt = Random.FRandRange(0.75f, 1.0f);
	const double Quiet = 30.0;		// seconds at the start with nothing going on
	double NextStrike = 0.0;
	const float Hours = Plan.HoursPerSecond;
	Plan.Ground.Reserve(FMath::CeilToInt32(Plan.Horizon));
	for (int32 Second = 0; Second < Plan.Horizon; ++Second)
	{
		const FAeroWeatherState W = Plan.WeatherAt(Second);
		const bool bFreezing = W.AirTemperatureC <= 1.0f;
		const float RainMm = bFreezing ? 0.0f : W.PrecipitationMmPerHour * Hours;
		const float SnowMm = bFreezing ? W.PrecipitationMmPerHour * Hours : 0.0f;
		State.Soil += RainMm / 45.0f * (1.0f - State.Soil) - State.Soil * Hours / 14.0f;
		State.River += RainMm / 30.0f * (0.5f + 0.5f * State.Soil) - State.River * Hours / 2.5f;
		State.Fuel += RainMm > 0.05f * Hours ? -RainMm * 0.10f
			: Hours * 0.06f * FMath::Clamp((W.AirTemperatureC - 5.0f) / 20.0f, 0.0f, 1.5f) * (1.0f + W.WindSpeedMps / 8.0f);
		State.Snow += SnowMm / 45.0f - State.Snow * Hours * (bFreezing ? 0.01f : 0.4f);
		State.Soil = FMath::Clamp(State.Soil, 0.0f, 1.0f);
		State.Fuel = FMath::Clamp(State.Fuel, 0.0f, 1.0f);
		State.Snow = FMath::Clamp(State.Snow, 0.0f, 1.0f);
		Plan.Ground.Add(State);

		const bool bStorm = Plan.LegAt(Second).bThunder && Second > Plan.LegAt(Second).Start + Plan.LegAt(Second).BlendSeconds * 0.5;
		if (bStorm && Second >= NextStrike)
		{
			NextStrike = Second + Random.FRandRange(4.0f, 14.0f);
			const FAeroTerrainCell& Cell = Survey.Cells[Random.RandHelper(Survey.Cells.Num())];
			const FVector Offset(Random.FRandRange(-1800.0f, 1800.0f), Random.FRandRange(-1800.0f, 1800.0f), 0.0);
			if (Cell.bValid)
			{
				Plan.Strikes.Add({ Second + 0.0, Cell.Ground + Offset });
				if (Second > Quiet && AeroSuitability(EAeroDisasterType::ForestFire, Cell) > 0.0 && IsFree(Cell.Ground)
					&& Random.FRand() < 0.5f * State.Fuel * State.Fuel && Plan.Hazards.Num() < MaxHazards
					&& !Plan.Hazards.ContainsByPredicate([](const FAeroPlannedHazard& H) { return H.Type == EAeroDisasterType::ForestFire; }))
				{
					Plan.Hazards.Add({ EAeroDisasterType::ForestFire, Cell.Ground + Offset, Second + 2.0, FMath::Clamp(0.4f + 0.6f * State.Fuel, 0.55f, 1.0f), TEXT("lightning in dry forest") });
				}
			}
		}
		if (Second < Quiet) continue;

		auto Happens = [&](float PerHour) { return Random.FRand() < PerHour * Hours; };
		const float Jitter = Random.FRandRange(0.0f, 0.3f);
		if (Happens(3.0f * FMath::Square(Excess(State.Soil, 0.5f))) )
			Place(EAeroDisasterType::Landslide, Second, 0.6f + 0.5f * Excess(State.Soil, 0.5f) + Jitter, TEXT("slope soaked by rain"));
		if (State.River > FloodAt && Happens(6.0f))
			Place(EAeroDisasterType::Flood, Second, 0.55f + 0.3f * (State.River - FloodAt) + Jitter, TEXT("river swollen by heavy rain"));
		if (RainMm <= 0.0f && Happens(1.6f * FMath::Square(Excess(State.Fuel, 0.45f)) * (1.0f + W.WindSpeedMps / 5.0f)))
			Place(EAeroDisasterType::ForestFire, Second, 0.4f + 0.5f * State.Fuel + Jitter, TEXT("dry forest and wind"));
		if (Happens(3.0f * FMath::Square(Excess(State.Snow, 0.4f)) * (W.WindSpeedMps > 5.0f ? 1.5f : 1.0f)))
			Place(EAeroDisasterType::Avalanche, Second, 0.55f + 0.4f * State.Snow + Jitter, TEXT("fresh snow on a steep slope"));
		if (bStorm && W.WindSpeedMps > 7.0f && Happens(1.4f))
			Place(EAeroDisasterType::StormDamage, Second, 0.6f + Jitter, TEXT("thunderstorm downburst"));
		if (Happens(0.05f))
		{
			const float Magnitude = 0.65f + Jitter;
			if (Place(EAeroDisasterType::Earthquake, Second, Magnitude, TEXT("fault movement")))
			{
				const FVector Epicentre = Plan.Hazards.Last().Origin;
				if (Random.FRand() < 0.85f)
					Place(EAeroDisasterType::StructuralDamage, Second + Random.FRandRange(8.0f, 25.0f), Magnitude, TEXT("shaken by the earthquake"), &Epicentre, 30000.0);
				if (Random.FRand() < 0.25f + State.Soil)
					Place(EAeroDisasterType::Landslide, Second + Random.FRandRange(10.0f, 40.0f), Magnitude, TEXT("slope shaken loose by the earthquake"), &Epicentre, 30000.0);
			}
		}
	}
	return Plan;
}

bool UAeroLivingWorldSubsystem::DoesSupportWorldType(const EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

const FAeroTerrainSurvey& UAeroLivingWorldSubsystem::GetSurvey()
{
	if (Survey.Cells.IsEmpty())
	{
		const auto* Dock = AAeroDockingStation::FindPrimary(GetWorld());
		const FVector Around = Dock ? Dock->GetActorLocation() : FVector::ZeroVector;
		const double Start = FPlatformTime::Seconds();
		Survey.Build(*GetWorld(), Around, GetTrees());
		UE_LOG(LogAeroSentinel, Log, TEXT("Surveyed the terrain around the dock in %.2f s: %d trees"),
			FPlatformTime::Seconds() - Start, Trees.Num());
	}
	return Survey;
}

const TArray<FAeroTree>& UAeroLivingWorldSubsystem::GetTrees()
{
	if (!Trees.IsEmpty()) return Trees;
	for (TActorIterator<AActor> Actor(GetWorld()); Actor; ++Actor)
	{
		TInlineComponentArray<UInstancedStaticMeshComponent*> Kits(*Actor);
		for (UInstancedStaticMeshComponent* Kit : Kits)
		{
			const FString Name = Kit->GetStaticMesh() ? Kit->GetStaticMesh()->GetName() : FString();
			if (!Name.Contains(TEXT("Conifer")) && !Name.Contains(TEXT("Broadleaf"))) continue;
			for (int32 Index = 0; Index < Kit->GetInstanceCount(); ++Index)
			{
				FTransform Tree;
				Kit->GetInstanceTransform(Index, Tree, true);
				Trees.Add({ Tree.GetLocation(), Kit, Index });
			}
		}
	}
	return Trees;
}

const FAeroWorldPlan& UAeroLivingWorldSubsystem::Begin(int32 Seed, double Start)
{
	StartSimSeconds = Start;
	Plan = FAeroWorldPlan::Make(Seed, GetHorizon(), GetSurvey());
	bRunning = true;
	return Plan;
}

const FAeroWorldPlan& UAeroLivingWorldSubsystem::Continue()
{
	StartSimSeconds += Plan.Horizon;
	const FAeroWorldPlan Last = MoveTemp(Plan);
	Plan = FAeroWorldPlan::Make(static_cast<int32>(HashCombineFast(GetTypeHash(Last.Seed), 1u) & MAX_int32), Last.Horizon, Survey, &Last);
	return Plan;
}

double UAeroLivingWorldSubsystem::GetHorizon() const
{
	return Horizon > 0.0 ? Horizon : GetDefault<UAeroSimSettings>()->LivingWorldHorizonSimSeconds;
}

double UAeroLivingWorldSubsystem::GetPlanTime() const
{
	const auto* Clock = GetWorld()->GetSubsystem<UAeroSimClockSubsystem>();
	return Clock ? Clock->GetSimulationSeconds() - StartSimSeconds : 0.0;
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAeroWorldPlanTest, "AeroSentinel.LivingWorld.Plan",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FAeroWorldPlanTest::RunTest(const FString& Parameters)
{
	// A made-up valley with a wooded, steep side and a few houses.
	FAeroTerrainSurvey Survey;
	Survey.Cells.Init(FAeroTerrainCell(), FAeroTerrainSurvey::Side * FAeroTerrainSurvey::Side);
	const double Half = Survey.SpacingCm * (Survey.Side - 1) / 2.0;
	for (int32 Index = 0; Index < Survey.Cells.Num(); ++Index)
	{
		FAeroTerrainCell& Cell = Survey.Cells[Index];
		const int32 X = Index % Survey.Side, Y = Index / Survey.Side;
		Cell.Ground = FVector(X * Survey.SpacingCm - Half, Y * Survey.SpacingCm - Half, 0.0);
		Cell.bValid = true;
		Cell.Slope = X > 15 ? 0.8f : 0.1f;
		Cell.HollowM = X < 8 ? 6.0f : 0.0f;
		Cell.Trees = Y > 12 ? 8 : 0;
		Cell.bBuilt = X % 7 == 3 && Y < 12;
	}
	TMap<EAeroDisasterType, int32> Count;
	int32 Calm = 0, SoakedSlides = 0, Slides = 0, DryFires = 0, Fires = 0;
	constexpr int32 Worlds = 400;
	for (int32 Seed = 0; Seed < Worlds; ++Seed)
	{
		const FAeroWorldPlan Plan = FAeroWorldPlan::Make(Seed, 900.0, Survey);
		Calm += Plan.Hazards.IsEmpty();
		for (const FAeroPlannedHazard& Hazard : Plan.Hazards)
		{
			++Count.FindOrAdd(Hazard.Type);
			const FAeroGroundState Ground = Plan.GroundAt(Hazard.Time);
			if (Hazard.Cause.Contains(TEXT("rain")) && Hazard.Type == EAeroDisasterType::Landslide) { ++Slides; SoakedSlides += Ground.Soil > 0.5f; }
			if (Hazard.Type == EAeroDisasterType::ForestFire) { ++Fires; DryFires += Ground.Fuel > 0.3f; }
			TestTrue(TEXT("Severity"), Hazard.Severity >= 0.55f && Hazard.Severity <= 1.0f);
			TestTrue(TEXT("Not at the dock"), Hazard.Origin.Size2D() > NearestCm - 2000.0);
		}
		for (int32 Second = 0; Second < 900; Second += 60) TestTrue(TEXT("Flyable wind"), Plan.WeatherAt(Second).WindSpeedMps <= 10.0f);
	}
	const FAeroWorldPlan A = FAeroWorldPlan::Make(7, 900.0, Survey), B = FAeroWorldPlan::Make(7, 900.0, Survey);
	TestEqual(TEXT("Same seed, same number of hazards"), A.Hazards.Num(), B.Hazards.Num());
	for (int32 Index = 0; Index < A.Hazards.Num(); ++Index) TestEqual(TEXT("Same seed, same places"), A.Hazards[Index].Origin, B.Hazards[Index].Origin);
	const FAeroWorldPlan Next = FAeroWorldPlan::Make(8, 900.0, Survey, &A);
	TestEqual(TEXT("The ground carries over"), Next.GroundAt(0).Soil, A.GroundAt(900).Soil, 0.02f);
	TestTrue(TEXT("Rain landslides follow wet soil"), Slides > 0 && SoakedSlides == Slides);
	TestTrue(TEXT("Fires need dry forest"), Fires > 0 && DryFires == Fires);
	for (EAeroDisasterType Type : TEnumRange<EAeroDisasterType>())
	{
		if (Type == EAeroDisasterType::None) continue;
		AddInfo(FString::Printf(TEXT("%s: %d in %d worlds"), *AeroDisasterNames::TypeToName(Type), Count.FindRef(Type), Worlds));
		TestTrue(*(AeroDisasterNames::TypeToName(Type) + TEXT(" occurs")), Count.FindRef(Type) >= 12);
	}
	AddInfo(FString::Printf(TEXT("Calm worlds: %d of %d"), Calm, Worlds));
	TestTrue(TEXT("Some worlds stay calm, most do not"), Calm > Worlds / 50 && Calm < Worlds / 3);
	return true;
}
#endif
