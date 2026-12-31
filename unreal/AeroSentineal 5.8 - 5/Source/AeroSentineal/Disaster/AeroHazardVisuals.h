// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

class AActor;
class UInstancedStaticMeshComponent;
class UProceduralMeshComponent;

/**
 * Building blocks for drawing hazards. Everything drawn is a function of simulated time and a seed, so the same
 * scenario looks the same at any frame rate and the labels always describe what the picture shows.
 */
namespace AeroHazard
{
	/** Components with this tag are effects around a hazard (smoke, dust), not the hazard a label should box. */
	extern const FName UnlabelledTag;

	/** False in a run without a renderer, where nothing has to be drawn. */
	bool CanDraw();

	struct FPiece
	{
		FTransform Transform;
		/** Colour, and opacity or strength in A. */
		FLinearColor Colour = FLinearColor::White;
	};

	enum class ELook : uint8 { Solid, Puff, Flame, Tree };
	UInstancedStaticMeshComponent* AddPieces(AActor& Owner, const TCHAR* MeshPath, ELook Look);
	void SetPieces(UInstancedStaticMeshComponent* Component, const TArray<FPiece>& Pieces);

	/** A surface built from triangles; Material is the name of an asset in the Disaster folder. */
	UProceduralMeshComponent* AddSurface(AActor& Owner, const TCHAR* Material);

	/** A grid of points in rows; hidden quads are left out. Vertices are relative to the component. */
	struct FSheet
	{
		int32 Columns = 0;
		TArray<FVector> Points;
		TArray<FLinearColor> Colours;
		TArray<FVector2D> UV;
		TBitArray<> Hidden;	// per point; a quad is drawn when any of its corners is not hidden
	};
	void SetSheet(UProceduralMeshComponent* Component, const FSheet& Sheet, int32 Section = 0);

	/** Billowing smoke, dust or powder snow: puffs that are born, rise, drift, swell and fade. */
	struct FPuffs
	{
		int32 Count = 40;
		int32 Seed = 1;
		float LifeSeconds = 10.0f;
		float RiseCmPerSec = 150.0f;
		FVector Drift = FVector::ZeroVector;	// cm/s
		float SizeFromCm = 300.0f, SizeToCm = 1500.0f;
		FLinearColor From = FLinearColor(0.2f, 0.2f, 0.2f), To = FLinearColor(0.4f, 0.4f, 0.4f);
		float Opacity = 0.6f;
	};
	void SetPuffs(UInstancedStaticMeshComponent* Component, const FPuffs& Puffs, double Time, TFunctionRef<FVector(FRandomStream&)> Source);

	/** Height of the terrain below or above a point; the point's own height where there is none. */
	FVector OnGround(UWorld& World, const FVector& Point);

	/** A value every ground and plant material reads, such as the burnt area. */
	void SetSurfaceValue(UWorld* World, FName Name, const FLinearColor& Value);
}

/** Trees of the level that a hazard moves. They are hidden in the forest while the hazard draws them itself. */
class FAeroTakenTrees
{
public:
	struct FTree { FTransform Transform; int32 Mesh = 0; TWeakObjectPtr<UInstancedStaticMeshComponent> Kit; int32 Index = 0; };

	bool IsTaken() const { return bTaken; }
	void Take(AActor& Owner, TFunctionRef<bool(const FVector&)> Wanted, int32 Limit = 260);
	void GiveBack();
	/** Draw every tree where the hazard has put it. */
	void Draw(TFunctionRef<FTransform(const FTree&, int32)> Where);
	int32 Num() const { return Trees.Num(); }

private:
	bool bTaken = false;
	TArray<FTree> Trees;
	TArray<TWeakObjectPtr<UInstancedStaticMeshComponent>> Drawn;
};
