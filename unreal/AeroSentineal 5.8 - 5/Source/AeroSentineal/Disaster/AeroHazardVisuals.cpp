// Copyright AeroSentinel. All Rights Reserved.

#include "Disaster/AeroHazardVisuals.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "ProceduralMeshComponent.h"
#include "World/AeroHighlandLandscape.h"
#include "World/AeroLivingWorldSubsystem.h"

const FName AeroHazard::UnlabelledTag(TEXT("AeroUnlabelled"));

namespace
{
	UMaterialInterface* HazardMaterial(const TCHAR* Name)
	{
		return LoadObject<UMaterialInterface>(nullptr, *FString::Printf(TEXT("/Game/AeroSentinel/Disaster/%s.%s"), Name, Name));
	}

	void Prepare(UPrimitiveComponent& Component, AActor& Owner)
	{
		Component.SetMobility(EComponentMobility::Movable);
		Component.SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component.SetGenerateOverlapEvents(false);
		Component.bAffectDistanceFieldLighting = false;
		Component.SetupAttachment(Owner.GetRootComponent());
	}
}

bool AeroHazard::CanDraw()
{
	return FApp::CanEverRender();
}

UInstancedStaticMeshComponent* AeroHazard::AddPieces(AActor& Owner, const TCHAR* MeshPath, ELook Look)
{
	UInstancedStaticMeshComponent* Component = NewObject<UInstancedStaticMeshComponent>(&Owner);
	Prepare(*Component, Owner);
	Component->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, MeshPath));
	Component->SetNumCustomDataFloats(4);
	const bool bSoft = Look == ELook::Puff || Look == ELook::Flame;
	Component->SetCastShadow(!bSoft);
	if (Look == ELook::Puff) Component->ComponentTags.Add(UnlabelledTag);
	if (Look != ELook::Tree)
	{
		UMaterialInterface* Material = HazardMaterial(Look == ELook::Puff ? TEXT("M_AeroHazardPuff")
			: Look == ELook::Flame ? TEXT("M_AeroHazardFlame") : TEXT("M_AeroHazardSolid"));
		for (int32 Slot = 0; Slot < Component->GetNumMaterials(); ++Slot) Component->SetMaterial(Slot, Material);
	}
	Component->RegisterComponent();
	return Component;
}

void AeroHazard::SetPieces(UInstancedStaticMeshComponent* Component, const TArray<FPiece>& Pieces)
{
	if (!Component) return;
	TArray<FTransform> Transforms;
	Transforms.Reserve(Pieces.Num());
	for (const FPiece& Piece : Pieces) Transforms.Add(Piece.Transform);
	if (Component->GetInstanceCount() != Pieces.Num())
	{
		Component->ClearInstances();
		Component->AddInstances(Transforms, false, true, false);
	}
	else if (!Pieces.IsEmpty())
	{
		Component->BatchUpdateInstancesTransforms(0, Transforms, true, false, true);
	}
	for (int32 Index = 0; Index < Pieces.Num(); ++Index)
	{
		const FLinearColor& C = Pieces[Index].Colour;
		const float Data[4] = { C.R, C.G, C.B, C.A };
		Component->SetCustomData(Index, MakeArrayView(Data, 4), false);
	}
	Component->MarkRenderStateDirty();
}

UProceduralMeshComponent* AeroHazard::AddSurface(AActor& Owner, const TCHAR* Material)
{
	UProceduralMeshComponent* Component = NewObject<UProceduralMeshComponent>(&Owner);
	Prepare(*Component, Owner);
	Component->SetCastShadow(false);
	Component->SetMaterial(0, HazardMaterial(Material));
	Component->RegisterComponent();
	return Component;
}

void AeroHazard::SetSheet(UProceduralMeshComponent* Component, const FSheet& Sheet, int32 Section)
{
	if (!Component || Sheet.Columns < 2) return;
	const int32 Rows = Sheet.Points.Num() / Sheet.Columns;
	const auto At = [&Sheet, Rows](int32 Column, int32 Row)
	{
		return Sheet.Points[FMath::Clamp(Row, 0, Rows - 1) * Sheet.Columns + FMath::Clamp(Column, 0, Sheet.Columns - 1)];
	};
	TArray<FVector> Normals;
	Normals.Reserve(Sheet.Points.Num());
	TArray<int32> Triangles;
	for (int32 Row = 0; Row < Rows; ++Row)
	{
		for (int32 Column = 0; Column < Sheet.Columns; ++Column)
		{
			FVector Normal = FVector::CrossProduct(At(Column + 1, Row) - At(Column - 1, Row), At(Column, Row + 1) - At(Column, Row - 1)).GetSafeNormal();
			Normals.Add(Normal.Z < 0.0 ? -Normal : Normal);
			if (Row + 1 >= Rows || Column + 1 >= Sheet.Columns) continue;
			const int32 A = Row * Sheet.Columns + Column, B = A + 1, C = A + Sheet.Columns, D = C + 1;
			if (!Sheet.Hidden.IsEmpty() && Sheet.Hidden[A] && Sheet.Hidden[B] && Sheet.Hidden[C] && Sheet.Hidden[D]) continue;
			// Grids run either way round, and a face seen from behind would be lit from below.
			const bool bTurned = FVector::CrossProduct(Sheet.Points[B] - Sheet.Points[A], Sheet.Points[C] - Sheet.Points[A]).Z > 0.0;
			if (bTurned) Triangles.Append({ A, C, B, B, C, D });
			else Triangles.Append({ A, B, C, B, D, C });
		}
	}
	if (Triangles.IsEmpty())
	{
		Component->ClearMeshSection(Section);
		return;
	}
	const FProcMeshSection* Old = Component->GetProcMeshSection(Section);
	if (Old && Old->ProcVertexBuffer.Num() == Sheet.Points.Num() && Old->ProcIndexBuffer.Num() == Triangles.Num() && Sheet.Hidden.IsEmpty())
	{
		Component->UpdateMeshSection_LinearColor(Section, Sheet.Points, Normals, Sheet.UV, Sheet.Colours, {}, false);
	}
	else
	{
		Component->CreateMeshSection_LinearColor(Section, Sheet.Points, Triangles, Normals, Sheet.UV, Sheet.Colours, {}, false, false);
	}
}

void AeroHazard::SetPuffs(UInstancedStaticMeshComponent* Component, const FPuffs& Puffs, double Time, TFunctionRef<FVector(FRandomStream&)> Source)
{
	TArray<FPiece> Pieces;
	Pieces.SetNum(Puffs.Count);
	for (int32 Slot = 0; Slot < Puffs.Count; ++Slot)
	{
		FRandomStream Fixed(HashCombineFast(Puffs.Seed, Slot * 7919));
		const double Life = Puffs.LifeSeconds * Fixed.FRandRange(0.75f, 1.3f);
		const double Turns = Time / Life + Fixed.FRand();
		const int32 Generation = FMath::FloorToInt32(Turns);
		const float Age = static_cast<float>(Turns - Generation);
		FRandomStream Random(HashCombineFast(HashCombineFast(Puffs.Seed, Slot), Generation));
		const double Seconds = Age * Life;
		// Hot air slows as it cools, and the wind takes hold of it higher up.
		const double Rise = Puffs.RiseCmPerSec * Random.FRandRange(0.7f, 1.3f) * Seconds * (1.0 - 0.35 * Age);
		const FVector Swirl(FMath::Sin(Seconds * 0.7 + Slot), FMath::Cos(Seconds * 0.6 + Slot * 1.7), 0.0);
		const float Size = FMath::Lerp(Puffs.SizeFromCm, Puffs.SizeToCm, FMath::Sqrt(Age)) * Random.FRandRange(0.75f, 1.25f);
		FPiece& Piece = Pieces[Slot];
		Piece.Transform = FTransform(FRotator(Random.FRandRange(-180.f, 180.f), Random.FRandRange(-180.f, 180.f) + 12.0 * Seconds, 0.0),
			Source(Random) + FVector(0, 0, Rise) + Puffs.Drift * Seconds * (0.4 + 0.6 * Age) + Swirl * Size * 0.12,
			FVector(1.0, 0.9, 0.8) * Size / 100.0);
		Piece.Colour = FMath::Lerp(Puffs.From, Puffs.To, Age);
		Piece.Colour.A = Puffs.Opacity * FMath::Min(Age * 6.0f, 1.0f) * FMath::Square(1.0f - Age);
	}
	SetPieces(Component, Pieces);
}

FVector AeroHazard::OnGround(UWorld& World, const FVector& Point)
{
	FHitResult Hit;
	return AAeroHighlandLandscape::TraceTerrain(World, Point, Hit) ? FVector(Point.X, Point.Y, Hit.ImpactPoint.Z) : Point;
}

void AeroHazard::SetSurfaceValue(UWorld* World, FName Name, const FLinearColor& Value)
{
	UMaterialParameterCollection* Collection = World && CanDraw()
		? LoadObject<UMaterialParameterCollection>(nullptr, TEXT("/Game/AeroSentinel/Disaster/MPC_AeroSurface.MPC_AeroSurface")) : nullptr;
	if (!Collection) return;
	if (UMaterialParameterCollectionInstance* Instance = World->GetParameterCollectionInstance(Collection)) Instance->SetVectorParameterValue(Name, Value);
}

void FAeroTakenTrees::Take(AActor& Owner, TFunctionRef<bool(const FVector&)> Wanted, int32 Limit)
{
	if (bTaken) return;
	bTaken = true;
	auto* Living = Owner.GetWorld()->GetSubsystem<UAeroLivingWorldSubsystem>();
	if (!Living) return;
	TMap<UStaticMesh*, int32> Meshes;
	for (const FAeroTree& Tree : Living->GetTrees())
	{
		if (Trees.Num() >= Limit) break;
		UInstancedStaticMeshComponent* Kit = Tree.Kit.Get();
		FTransform Transform;
		if (!Kit || !Wanted(Tree.Location) || !Kit->GetInstanceTransform(Tree.Index, Transform, true)) continue;
		if (Transform.GetScale3D().Z < 0.05) continue;	// another hazard already has it
		int32* Mesh = Meshes.Find(Kit->GetStaticMesh());
		if (!Mesh)
		{
			Mesh = &Meshes.Add(Kit->GetStaticMesh(), Drawn.Num());
			Drawn.Add(AeroHazard::CanDraw() ? AeroHazard::AddPieces(Owner, *Kit->GetStaticMesh()->GetPathName(), AeroHazard::ELook::Tree) : nullptr);
		}
		Trees.Add({ Transform, *Mesh, Kit, Tree.Index });
		FTransform Away = Transform;
		Away.SetScale3D(FVector(0.01));
		Away.AddToTranslation(FVector(0, 0, -20000));
		Kit->UpdateInstanceTransform(Tree.Index, Away, true, true, true);
	}
}

void FAeroTakenTrees::GiveBack()
{
	for (const FTree& Tree : Trees)
	{
		if (UInstancedStaticMeshComponent* Kit = Tree.Kit.Get()) Kit->UpdateInstanceTransform(Tree.Index, Tree.Transform, true, true, true);
	}
	for (const auto& Component : Drawn) if (Component.IsValid()) Component->DestroyComponent();
	Trees.Reset();
	Drawn.Reset();
	bTaken = false;
}

void FAeroTakenTrees::Draw(TFunctionRef<FTransform(const FTree&, int32)> Where)
{
	TArray<TArray<AeroHazard::FPiece>> Pieces;
	Pieces.SetNum(Drawn.Num());
	for (int32 Index = 0; Index < Trees.Num(); ++Index) Pieces[Trees[Index].Mesh].Add({ Where(Trees[Index], Index) });
	for (int32 Mesh = 0; Mesh < Drawn.Num(); ++Mesh) AeroHazard::SetPieces(Drawn[Mesh].Get(), Pieces[Mesh]);
}
