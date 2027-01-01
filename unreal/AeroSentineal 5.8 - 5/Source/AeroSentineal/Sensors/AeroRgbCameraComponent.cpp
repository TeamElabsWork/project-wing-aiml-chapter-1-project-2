// Copyright AeroSentinel. All Rights Reserved.
#include "Sensors/AeroRgbCameraComponent.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Disaster/AeroHazardVisuals.h"
#include "ProceduralMeshComponent.h"
#include "Core/AeroLog.h"
#include "Dom/JsonObject.h"
#include "Drone/AeroDronePawn.h"
#include "Drone/AeroFlightReport.h"
#include "Engine/TextureRenderTarget2D.h"
#include "HAL/IConsoleManager.h"
#include "ImageWriteQueue.h"
#include "ImageWriteTask.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RHIGPUReadback.h"
#include "Sensors/AeroRecordWriter.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Engine/World.h"
#include "Kismet/GameplayStatics.h"
#include "World/AeroWeatherDirector.h"
#include "Algo/BinarySearch.h"
#include "Core/AeroDatasetManifest.h"
#include "Disaster/AeroDisasterActor.h"
#include "Disaster/AeroDisasterSubsystem.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "EngineUtils.h"
#include "StaticMeshResources.h"

namespace
{
	TAutoConsoleVariable<int32> CameraFrames(TEXT("aero.CameraFrames"), 1,
		TEXT("Render RGB and thermal camera frames. 0 keeps sensor annotations and skips the extra scene renders."));

	/**
	 * Class name -> mask pixel value, from the frozen taxonomy.
	 *
	 * Stored in the record so a mask can be decoded without knowing this build: 0 is background and a
	 * class keeps a stable value because the taxonomy itself is frozen and versioned.
	 */
	TSharedRef<FJsonObject> MakeMaskClassMap()
	{
		TSharedRef<FJsonObject> Classes = MakeShared<FJsonObject>();
		for (int32 ClassIndex = 0; ClassIndex < AeroDataset::GetLabelClassCount(); ++ClassIndex)
		{
			Classes->SetNumberField(AeroDataset::GetLabelClassName(ClassIndex), ClassIndex + 1);
		}
		return Classes;
	}

	// CaptureScene queued the scene at sensor time. Copy it now, then map the
	// staging texture only after the GPU fence signals on a later render frame.
	void ReadCameraPixels(FTextureRenderTargetResource* Target,
		TFunction<void(TUniquePtr<FImagePixelData>)> OnReady)
	{
		ENQUEUE_RENDER_COMMAND(AeroCopyCamera)(
			[Target, OnReady = MoveTemp(OnReady)](FRHICommandListImmediate& Commands) mutable
			{
				const FTextureRHIRef Texture = Target->GetRenderTargetTexture();
				if (!Texture || Texture->GetFormat() != PF_B8G8R8A8)
				{
					OnReady(nullptr);
					return;
				}
				const FIntPoint Size = Texture->GetDesc().Extent;
				const auto Readback = MakeShared<FRHIGPUTextureReadback>(TEXT("AeroCamera"));
				FRDGBuilder Graph(Commands);
				AddEnqueueCopyPass(Graph, &Readback.Get(), RegisterExternalTexture(Graph, Texture, TEXT("AeroCamera")));
				Graph.Execute();
				const auto Handle = MakeShared<FDelegateHandle>();
				*Handle = FCoreDelegates::OnEndFrameRT.AddLambda([Readback, Size, Handle, OnReady = MoveTemp(OnReady)]()
				{
					if (!Readback->IsReady()) return;
					int32 Pitch = 0, Height = 0;
					const FColor* Source = static_cast<const FColor*>(Readback->Lock(Pitch, &Height));
					TUniquePtr<FImagePixelData> Result;
					if (Source && Pitch >= Size.X && Height >= Size.Y)
					{
						TArray64<FColor> Pixels;
						Pixels.SetNumUninitialized(static_cast<int64>(Size.X) * Size.Y);
						for (int32 Y = 0; Y < Size.Y; ++Y)
						{
							FMemory::Memcpy(Pixels.GetData() + Y * Size.X, Source + Y * Pitch, Size.X * sizeof(FColor));
						}
						Result = MakeUnique<TImagePixelData<FColor>>(Size, MoveTemp(Pixels));
					}
					if (Source) Readback->Unlock();
					OnReady(MoveTemp(Result));
					FCoreDelegates::OnEndFrameRT.Remove(*Handle);
				});
			});
	}

	/** World points spread evenly over the surface of everything a hazard draws. */
	void SampleHazardSurface(const AAeroDisasterActor& Hazard, int32 PointsPerMesh, TArray<FVector>& OutPoints)
	{
		FRandomStream Pick(1); // the same points every frame, so a still scene keeps a still box
		TInlineComponentArray<UProceduralMeshComponent*> Surfaces(&Hazard);
		for (UProceduralMeshComponent* Surface : Surfaces)
		{
			int32 Triangles = 0;
			for (int32 Section = 0; Section < Surface->GetNumSections(); ++Section) Triangles += Surface->GetProcMeshSection(Section)->ProcIndexBuffer.Num() / 3;
			for (int32 Section = 0; Section < Surface->GetNumSections(); ++Section)
			{
				const FProcMeshSection& Mesh = *Surface->GetProcMeshSection(Section);
				const int32 Count = Mesh.ProcIndexBuffer.Num() / 3;
				for (int32 Point = 0; Point < FMath::DivideAndRoundUp(PointsPerMesh * Count, FMath::Max(Triangles, 1)); ++Point)
				{
					if (Count == 0) break;
					const int32 First = Pick.RandHelper(Count) * 3;
					FVector Sum = FVector::ZeroVector;
					for (int32 Corner = 0; Corner < 3; ++Corner) Sum += Mesh.ProcVertexBuffer[Mesh.ProcIndexBuffer[First + Corner]].Position;
					OutPoints.Add(Surface->GetComponentTransform().TransformPosition(Sum / 3.0));
				}
			}
		}
		TInlineComponentArray<UStaticMeshComponent*> Meshes(&Hazard);
		for (const UStaticMeshComponent* Component : Meshes)
		{
			if (const auto* Pieces = Cast<UInstancedStaticMeshComponent>(Component))
			{
				// Loose pieces: points on the outside of each one. Smoke and dust around a hazard are not the hazard.
				if (Pieces->ComponentHasTag(AeroHazard::UnlabelledTag) || !Pieces->GetStaticMesh() || Pieces->GetInstanceCount() == 0) continue;
				const FBox Box = Pieces->GetStaticMesh()->GetBoundingBox();
				const bool bCube = Pieces->GetStaticMesh()->GetName() == TEXT("Cube");
				for (int32 Point = 0; Point < PointsPerMesh; ++Point)
				{
					FTransform Piece;
					Pieces->GetInstanceTransform(Point % Pieces->GetInstanceCount(), Piece, true);
					if (Piece.GetScale3D().GetAbsMax() < 0.05) continue;
					FVector Side = Pick.GetUnitVector();
					if (bCube) Side /= Side.GetAbsMax();
					OutPoints.Add(Piece.TransformPosition(Box.GetCenter() + Side * Box.GetExtent()));
				}
				continue;
			}
			const UStaticMesh* Mesh = Component->IsVisible() ? Component->GetStaticMesh() : nullptr;
			const FStaticMeshRenderData* RenderData = Mesh ? Mesh->GetRenderData() : nullptr;
			if (!RenderData || RenderData->LODResources.IsEmpty()) continue;
			const FStaticMeshLODResources& Lod = RenderData->LODResources[0];
			const FPositionVertexBuffer& Vertices = Lod.VertexBuffers.PositionVertexBuffer;
			const FIndexArrayView Indices = Lod.IndexBuffer.GetArrayView();
			if (!Vertices.GetVertexData() || Indices.Num() < 3) continue;

			const FTransform& Transform = Component->GetComponentTransform();
			const auto Corner = [&](int32 Index)
			{
				return Transform.TransformPosition(FVector(Vertices.VertexPosition(Indices[Index])));
			};
			TArray<double> AreaUpTo;
			double Area = 0.0;
			for (int32 Index = 0; Index + 2 < Indices.Num(); Index += 3)
			{
				const FVector A = Corner(Index);
				Area += FVector::CrossProduct(Corner(Index + 1) - A, Corner(Index + 2) - A).Size();
				AreaUpTo.Add(Area);
			}
			if (Area <= 0.0) continue;

			FRandomStream Stream(1); // the same points every frame, so a still scene keeps a still box
			for (int32 Point = 0; Point < PointsPerMesh; ++Point)
			{
				const double Target = Area * (Point + 0.5) / PointsPerMesh;
				const int32 Triangle = FMath::Min(Algo::LowerBound(AreaUpTo, Target), AreaUpTo.Num() - 1) * 3;
				double U = Stream.FRand(), V = Stream.FRand();
				if (U + V > 1.0) { U = 1.0 - U; V = 1.0 - V; }
				const FVector A = Corner(Triangle);
				OutPoints.Add(A + (Corner(Triangle + 1) - A) * U + (Corner(Triangle + 2) - A) * V);
			}
		}
	}

	// All UObject-derived values have already been snapshotted. The queue owns this task across EndPlay.
	class FAnnotatedFrame final : public IImageWriteTaskBase
	{
		public:
			FAnnotatedFrame(TSharedRef<FImageWriteTask> InImage, TSharedPtr<FJsonObject> InRecord,
				const FString& InDirectory, const FString& InName, TSharedPtr<FAeroFlightReport> InReport, const FString& InSensor,
				const FString& InLabelPath, const FString& InLabelText,
				const FString& InMaskPath, TArray64<FColor>&& InMaskPixels, const FIntPoint& InMaskSize)
				: Image(MoveTemp(InImage)), Record(MoveTemp(InRecord)), Directory(InDirectory), Name(InName),
				  Report(MoveTemp(InReport)), Sensor(InSensor), LabelPath(InLabelPath), LabelText(InLabelText),
				  MaskPath(InMaskPath), MaskPixels(MoveTemp(InMaskPixels)), MaskSize(InMaskSize) {}

		bool RunTask() override
		{
			if (!Image->RunTask())
			{
				OnAbandoned();
				return false;
			}
			if (Report) Report->CompleteCamera(Sensor, true);
			if (!LabelPath.IsEmpty())
			{
				// Written even when empty: a frame containing no hazard is a verified negative, and a
				// missing file would be indistinguishable from a label that was never produced.
					IFileManager::Get().MakeDirectory(*FPaths::GetPath(LabelPath), true);
					FFileHelper::SaveStringToFile(LabelText, *LabelPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
				}

				// The mask rides in this same task, so it can never outlive a frame that failed to encode:
				// a mask on disk always has the image it describes beside it.
				if (!MaskPath.IsEmpty() && MaskPixels.Num() == static_cast<int64>(MaskSize.X) * MaskSize.Y)
				{
					TSharedRef<FImageWriteTask> MaskImage = MakeShared<FImageWriteTask>();
					MaskImage->Format = EImageFormat::PNG;
					MaskImage->Filename = MaskPath;
					MaskImage->PixelData = MakeUnique<TImagePixelData<FColor>>(MaskSize, MoveTemp(MaskPixels));
					// A label image is data, not a picture: no transfer function, no alpha to preserve.
					MaskImage->PixelPreProcessors.Add([](FImagePixelData* Pixels) { Pixels->SetSRGB(false); });
					MaskImage->AddPreProcessorToSetAlphaOpaque();
					IFileManager::Get().MakeDirectory(*FPaths::GetPath(MaskPath), true);
					if (!MaskImage->RunTask())
					{
						UE_LOG(LogAeroSentinel, Warning, TEXT("Failed to write segmentation mask %s"), *MaskPath);
						if (Record) Record->SetStringField(TEXT("mask_status"), TEXT("write_failed"));
					}
				}

				return !Record || !AeroRecord::SaveRecord(Record.ToSharedRef(), Directory, Name).IsEmpty();
		}

		void OnAbandoned() override
		{
			UE_LOG(LogAeroSentinel, Warning, TEXT("Abandoned camera export %s"), *Image->Filename);
			if (Report) Report->CompleteCamera(Sensor, false);
			if (Record)
			{
				Record->RemoveField(TEXT("frame_file"));
				Record->SetStringField(TEXT("frame_status"), TEXT("export_failed"));
				AeroRecord::SaveRecordAsync(Record.ToSharedRef(), Directory, Name);
			}
		}

	private:
		TSharedRef<FImageWriteTask> Image;
		TSharedPtr<FJsonObject> Record;
		FString Directory, Name;
		TSharedPtr<FAeroFlightReport> Report;
			FString Sensor;
			FString LabelPath, LabelText;
			FString MaskPath;
			TArray64<FColor> MaskPixels;
			FIntPoint MaskSize = FIntPoint::ZeroValue;
		};
}

UAeroRgbCameraComponent::UAeroRgbCameraComponent()
{
	SensorName = TEXT("RGB");
	CaptureIntervalSimSeconds = 5.0f;
	SceneCapture = CreateDefaultSubobject<USceneCaptureComponent2D>(TEXT("SceneCapture"));
	SceneCapture->SetupAttachment(this);
	SceneCapture->bCaptureEveryFrame = false;
	SceneCapture->bCaptureOnMovement = false;
	SceneCapture->bAlwaysPersistRenderingState = true; // without it the engine ignores the exposure set below
	SceneCapture->CaptureSource = ESceneCaptureSource::SCS_FinalColorLDR;
	SceneCapture->FOVAngle = FOVAngle;
}

void UAeroRgbCameraComponent::BeginPlay()
{
	Super::BeginPlay();
	RenderTarget = NewObject<UTextureRenderTarget2D>(this, TEXT("RT_Rgb"));
	// Encode in display space before 8-bit quantization to preserve dark foliage detail.
	RenderTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_RGBA8_SRGB;
	RenderTarget->ClearColor = FLinearColor::Black;
	RenderTarget->InitAutoFormat(ResolutionX, ResolutionY);
	RenderTarget->UpdateResourceImmediate(true);
	SceneCapture->TextureTarget = RenderTarget;
	SceneCapture->FOVAngle = FOVAngle;

	DepthTarget = NewObject<UTextureRenderTarget2D>(this, TEXT("RT_Depth"));
	DepthTarget->RenderTargetFormat = ETextureRenderTargetFormat::RTF_R32f;
	DepthTarget->ClearColor = FLinearColor::Black;
	DepthTarget->InitAutoFormat(ResolutionX, ResolutionY);
	DepthTarget->UpdateResourceImmediate(true);
	DepthCapture = NewObject<USceneCaptureComponent2D>(this, TEXT("DepthCapture"));
	DepthCapture->SetupAttachment(SceneCapture);
	DepthCapture->bCaptureEveryFrame = false;
	DepthCapture->bCaptureOnMovement = false;
	DepthCapture->CaptureSource = ESceneCaptureSource::SCS_SceneDepth;
	DepthCapture->FOVAngle = FOVAngle;
	DepthCapture->TextureTarget = DepthTarget;
	DepthCapture->HiddenActors.AddUnique(GetOwner());
	DepthCapture->RegisterComponent();
	// The sensor mounts at the airframe origin. Keep the vehicle out of its own optics.
	SceneCapture->HiddenActors.AddUnique(GetOwner());
}

bool UAeroRgbCameraComponent::ReadSceneDepth(TArray<FLinearColor>& OutDepth) const
{
	if (!DepthCapture || !DepthTarget) return false;
	DepthCapture->CaptureScene();
	FTextureRenderTargetResource* Resource = DepthTarget->GameThread_GetRenderTargetResource();
	return Resource && Resource->ReadLinearColorPixels(OutDepth, FReadSurfaceDataFlags(RCM_MinMax))
		&& OutDepth.Num() == ResolutionX * ResolutionY;
}

void UAeroRgbCameraComponent::CaptureSample(double SimulationSeconds)
{
	PendingImages.RemoveAll([](const TWeakPtr<FImageWriteTask>& Image) { return !Image.IsValid(); });
	const bool bRender = CameraFrames.GetValueOnGameThread() != 0 && SceneCapture && RenderTarget;
	const bool bExport = bRender && bWriteFramesToDisk && PendingImages.Num() < 2;
	const auto* Drone = Cast<AAeroDronePawn>(GetOwner());
	const auto Report = Drone ? Drone->GetFlightReport() : nullptr;
	if (Report)
	{
		if (bExport) Report->QueueCamera(SensorName);
		else if (!bWriteFramesToDisk || CameraFrames.GetValueOnGameThread() == 0) Report->SkipCamera(SensorName, TEXT("disabled"));
		else if (!bRender) Report->SkipCamera(SensorName, TEXT("no_render_target"));
		else Report->SkipCamera(SensorName, TEXT("backpressure"));
	}
	if (bRender && (!bWriteFramesToDisk || bExport))
	{
		if (const float Seen = LastBrightness->exchange(-1.0f); Seen >= 0.0f)
		{
			// Display values follow light to about the power 1/2.2.
			// The next picture may show another slope in another light, so one picture counts for little.
			ExposureCorrection = FMath::Clamp(ExposureCorrection + 0.25f * 2.2f * FMath::Log2(0.40f / FMath::Max(Seen, 0.05f)), -1.2f, 1.2f);
		}
		constexpr float ClearNoon = 3.8f;
		const auto* Weather = Cast<AAeroWeatherDirector>(UGameplayStatics::GetActorOfClass(this, AAeroWeatherDirector::StaticClass()));
		ExposureStops = ExposureCorrection + (Weather ? FMath::Clamp(FMath::Log2(ClearNoon / FMath::Max(Weather->GetGroundLight(), 0.01f)), -1.0f, 6.0f) : 0.0f);
		// The engine's own automatic exposure needs a camera that renders every frame, so it is set by hand here.
		FPostProcessSettings& Lens = SceneCapture->PostProcessSettings;
		Lens.bOverride_AutoExposureMethod = Lens.bOverride_AutoExposureApplyPhysicalCameraExposure = Lens.bOverride_AutoExposureBias = true;
		Lens.AutoExposureMethod = AEM_Manual;
		Lens.AutoExposureApplyPhysicalCameraExposure = false;
		Lens.AutoExposureBias = ExposureStops;
		SceneCapture->bCameraCutThisFrame = true; // seconds pass between frames: nothing of the last one may shine through
		SceneCapture->CaptureScene();
	}

	const FString Directory = AeroRecord::BuildSensorDirectory(this);
	const FString Name = AeroRecord::BuildBaseFileName(this);
	const FString LabelPath = FPaths::Combine(Directory, Name + TEXT(".txt"));
	const FString MaskPath = bWriteSegmentationMasks
		? FPaths::Combine(Directory, Name + TEXT("_mask.png"))
		: FString();
	FString LabelText;
	TSharedPtr<FJsonObject> Record;
	TArray64<FColor> MaskPixels;
	FIntPoint MaskSize = FIntPoint::ZeroValue;
	if (bWriteAnnotations)
	{
		Record = AeroRecord::BuildBaseRecord(this, SimulationSeconds);
		TSharedRef<FJsonObject> Camera = MakeShared<FJsonObject>();
		const double TanHalfHorizontal = FMath::Tan(FMath::DegreesToRadians(static_cast<double>(FOVAngle) * 0.5));
		Camera->SetNumberField(TEXT("width"), ResolutionX);
		Camera->SetNumberField(TEXT("height"), ResolutionY);
		Camera->SetNumberField(TEXT("fov_deg"), FOVAngle);
		Camera->SetNumberField(TEXT("exposure_stops"), ExposureStops);
		// Pinhole intrinsics, so a consumer can project ground truth into the frame without guessing at
		// this camera's model. FOVAngle is horizontal, which is the convention SceneCaptureComponent2D uses.
		Camera->SetNumberField(TEXT("fx_px"), (ResolutionX * 0.5) / TanHalfHorizontal);
		Camera->SetNumberField(TEXT("fy_px"), (ResolutionY * 0.5) / (TanHalfHorizontal * (static_cast<double>(ResolutionY) / ResolutionX)));
		Camera->SetNumberField(TEXT("cx_px"), ResolutionX * 0.5);
		Camera->SetNumberField(TEXT("cy_px"), ResolutionY * 0.5);
		Record->SetObjectField(TEXT("camera"), Camera);
		AddSensorFields(Record.ToSharedRef(), SimulationSeconds);
			if (bExport)
			{
				Record->SetStringField(TEXT("frame_file"), Name + TEXT(".png"));

				// Built now, not when the pixel readback lands: the boxes and the mask must describe the instant
				// this frame was rendered, and by readback time the airframe and the hazards have moved on.
				const FString AnnotationText = BuildImageAnnotations(Record.ToSharedRef(), LabelPath, MaskPixels, MaskSize);
				if (bWriteYoloLabels)
				{
					LabelText = AnnotationText;
				}

				if (MaskPixels.Num() > 0)
				{
					Record->SetStringField(TEXT("mask_file"), FPaths::GetCleanFilename(MaskPath));
					Record->SetStringField(TEXT("mask_encoding"), TEXT("gray8_label_class_index_plus_one"));
					Record->SetStringField(TEXT("mask_geometry"), TEXT("ground_footprint_circle_projected"));
					Record->SetObjectField(TEXT("mask_classes"), MakeMaskClassMap());
				}
			}
		else
		{
			Record->SetStringField(TEXT("frame_status"), bRender && bWriteFramesToDisk
				? TEXT("backpressure") : TEXT("disabled"));
			AeroRecord::SaveRecordAsync(Record.ToSharedRef(), Directory, Name);
		}
	}

	if (bExport)
	{
		IImageWriteQueue* Queue = &FModuleManager::LoadModuleChecked<IImageWriteQueueModule>(
			TEXT("ImageWriteQueue")).GetWriteQueue();
		TSharedRef<FImageWriteTask> Image = MakeShared<FImageWriteTask>();
		Image->Format = EImageFormat::PNG;
		Image->Filename = FPaths::Combine(Directory, Name + TEXT(".png"));
		ConfigureFrame(*Image);
		PendingImages.Add(Image);
		ReadCameraPixels(RenderTarget->GameThread_GetRenderTargetResource(),
			[Queue, Image, Seen = LastBrightness, Record, Directory, Name, Report, Sensor = SensorName, LabelPath, LabelText, MaskPath, MaskPixels = MoveTemp(MaskPixels), MaskSize](TUniquePtr<FImagePixelData> Pixels) mutable
			{
				if (const auto* Colours = Pixels && Pixels->GetType() == EImagePixelType::Color ? static_cast<const TImagePixelData<FColor>*>(Pixels.Get()) : nullptr)
				{
					int64 Sum = 0, Count = 0;
					for (int64 Index = 0; Index < Colours->Pixels.Num(); Index += 61, ++Count)
					{
						const FColor& C = Colours->Pixels[Index];
						Sum += (C.R + 2 * C.G + C.B) / 4;
					}
					Seen->store(Count ? Sum / (255.0f * Count) : -1.0f);
				}
				if (Pixels && Pixels->GetType() == EImagePixelType::Color)
				{
					Image->PixelData = MoveTemp(Pixels);
					if (Queue->Enqueue(MakeUnique<FAnnotatedFrame>(Image, Record, Directory, Name, Report, Sensor, LabelPath, LabelText, MaskPath, MoveTemp(MaskPixels), MaskSize), false).IsValid())
					{
						return;
					}
				}
				FAnnotatedFrame(Image, Record, Directory, Name, Report, Sensor, LabelPath, LabelText, MaskPath, MoveTemp(MaskPixels), MaskSize).OnAbandoned();
			});
	}
	RegisterSample(SimulationSeconds);
}

void UAeroRgbCameraComponent::ConfigureFrame(FImageWriteTask& Image) const
{
	// Preserve the render target's transfer function through staging and PNG encoding.
	Image.PixelPreProcessors.Add([bSourceSRGB = RenderTarget->IsSRGB()](FImagePixelData* Pixels)
	{
		Pixels->SetSRGB(bSourceSRGB);
	});
	Image.AddPreProcessorToSetAlphaOpaque();
}

bool UAeroRgbCameraComponent::ProjectToImage(const FVector& WorldPoint, FVector2D& OutNormalised) const
{
	if (!ProjectToImagePlane(WorldPoint, OutNormalised))
	{
		return false;
	}

	return OutNormalised.X >= 0.0 && OutNormalised.X <= 1.0
		&& OutNormalised.Y >= 0.0 && OutNormalised.Y <= 1.0;
}

bool UAeroRgbCameraComponent::ProjectToImagePlane(const FVector& WorldPoint, FVector2D& OutNormalised) const
{
	if (!SceneCapture || ResolutionX <= 0 || ResolutionY <= 0)
	{
		return false;
	}

	// Camera space: +X along the optical axis, +Y to the right, +Z up.
	const FVector Local = SceneCapture->GetComponentTransform().InverseTransformPosition(WorldPoint);
	if (Local.X <= 1.0)
	{
		// At or behind the near plane: the perspective divide there means nothing.
		return false;
	}

	const double TanHalfHorizontal = FMath::Tan(FMath::DegreesToRadians(static_cast<double>(FOVAngle) * 0.5));
	const double TanHalfVertical = TanHalfHorizontal * (static_cast<double>(ResolutionY) / static_cast<double>(ResolutionX));

	OutNormalised.X = ((Local.Y / Local.X) / TanHalfHorizontal) * 0.5 + 0.5;
	// Image rows run down, world +Z runs up.
	OutNormalised.Y = 0.5 - ((Local.Z / Local.X) / TanHalfVertical) * 0.5;

	return true;
}

void UAeroRgbCameraComponent::RasteriseMaskPolygon(TArray64<FColor>& Mask, const FIntPoint& MaskSize,
	const TArray<FVector2D>& PixelPoints, uint8 Value)
{
	if (Mask.Num() == 0 || PixelPoints.Num() < 3 || MaskSize.X <= 0 || MaskSize.Y <= 0)
	{
		return;
	}

	// Scanline fill. Taking the crossings of each row with the polygon's edges rather than clipping the
	// polygon to the frame is what lets a footprint that runs off the edge of the image fill correctly:
	// the columns are clamped as they are written, not as the geometry is built.
	double MinY = PixelPoints[0].Y;
	double MaxY = PixelPoints[0].Y;
	for (const FVector2D& Point : PixelPoints)
	{
		MinY = FMath::Min(MinY, Point.Y);
		MaxY = FMath::Max(MaxY, Point.Y);
	}

	const int32 FirstRow = FMath::Max(0, FMath::FloorToInt(MinY));
	const int32 LastRow = FMath::Min(MaskSize.Y - 1, FMath::CeilToInt(MaxY));
	const FColor Fill(Value, Value, Value, 255);

	TArray<double> Crossings;
	Crossings.Reserve(PixelPoints.Num());

	for (int32 Row = FirstRow; Row <= LastRow; ++Row)
	{
		const double ScanY = static_cast<double>(Row) + 0.5;
		Crossings.Reset();

		for (int32 Index = 0; Index < PixelPoints.Num(); ++Index)
		{
			const FVector2D& A = PixelPoints[Index];
			const FVector2D& B = PixelPoints[(Index + 1) % PixelPoints.Num()];
			if ((A.Y <= ScanY) == (B.Y <= ScanY))
			{
				continue;
			}

			Crossings.Add(A.X + ((ScanY - A.Y) / (B.Y - A.Y)) * (B.X - A.X));
		}

		if (Crossings.Num() < 2)
		{
			continue;
		}

		Crossings.Sort();
		for (int32 Pair = 0; Pair + 1 < Crossings.Num(); Pair += 2)
		{
			const int32 FirstColumn = FMath::Max(0, FMath::CeilToInt(Crossings[Pair] - 0.5));
			const int32 LastColumn = FMath::Min(MaskSize.X - 1, FMath::FloorToInt(Crossings[Pair + 1] - 0.5));
			for (int32 Column = FirstColumn; Column <= LastColumn; ++Column)
			{
				Mask[static_cast<int64>(Row) * MaskSize.X + Column] = Fill;
			}
		}
	}
}

FString UAeroRgbCameraComponent::BuildImageAnnotations(TSharedRef<FJsonObject> Record, const FString& LabelPath,
	TArray64<FColor>& OutMaskPixels, FIntPoint& OutMaskSize) const
{
	TArray<TSharedPtr<FJsonValue>> Entries;
	FString LabelText;

	// Allocated before anything can return early, so a frame with no hazard still produces a mask that is
	// entirely background. That is a verified negative, not a missing file.
	OutMaskPixels.Reset();
	OutMaskSize = FIntPoint::ZeroValue;
	if (bWriteSegmentationMasks && ResolutionX > 0 && ResolutionY > 0)
	{
		OutMaskSize = FIntPoint(ResolutionX, ResolutionY);
		OutMaskPixels.SetNumZeroed(static_cast<int64>(ResolutionX) * ResolutionY);
	}

	UWorld* World = GetWorld();
	const UAeroDisasterSubsystem* Disasters = World ? World->GetSubsystem<UAeroDisasterSubsystem>() : nullptr;
	if (!World || !Disasters)
	{
		Record->SetStringField(TEXT("annotation_status"), TEXT("no_disaster_subsystem"));
		return LabelText;
	}

	TArray<FAeroDisasterInstance> Instances;
	Disasters->GetInstances(Instances);
	TMap<FString, const AAeroDisasterActor*> Actors;
	for (TActorIterator<AAeroDisasterActor> It(World); It; ++It)
	{
		Actors.Add(It->MakeInstanceSnapshot().InstanceId, *It);
	}

	const FVector CameraLocation = GetComponentLocation();
	int32 VisibleCount = 0;
	TArray<FLinearColor> Depth;
	bool bDepthRequested = false;

	for (const FAeroDisasterInstance& Instance : Instances)
	{
		if (Instance.Phase == EAeroDisasterPhase::Idle || Instance.Phase == EAeroDisasterPhase::Terminated)
		{
			continue;
		}

		const int32 ClassIndex = AeroDataset::GetLabelClassIndex(Instance.DisasterType);
		if (ClassIndex == INDEX_NONE)
		{
			continue;
		}

		const double RadiusCm = FMath::Max(static_cast<double>(Instance.AffectedRadiusCm), 100.0);

		// Box what the picture shows: points on the hazard's own meshes, kept when nothing drawn is nearer.
		// Depth rather than a collision trace, because trees have no collision but do hide a hazard.
		double MinX = 1.0;
		double MinY = 1.0;
		double MaxX = 0.0;
		double MaxY = 0.0;
		int32 InFrame = 0;
		int32 Visible = 0;
		TArray<FVector> Points;
		if (const AAeroDisasterActor* const* Hazard = Actors.Find(Instance.InstanceId))
		{
			SampleHazardSurface(**Hazard, 800, Points);
		}
		const FTransform CameraInverse = SceneCapture->GetComponentTransform().Inverse();
		for (const FVector& Point : Points)
		{
			FVector2D Normalised;
			if (!ProjectToImage(Point, Normalised)) continue;
			++InFrame;
			if (!bDepthRequested)
			{
				bDepthRequested = true;
				if (!ReadSceneDepth(Depth))
				{
					Depth.Reset();
					UE_LOG(LogAeroSentinel, Warning, TEXT("%s: no scene depth; hidden hazards may be labelled"), *SensorName);
				}
			}
			if (!Depth.IsEmpty())
			{
				// The farthest of the 3x3 pixels around the point: a surface seen edge-on changes depth
				// by more than the tolerance within one pixel.
				const int32 PixelX = FMath::Min(static_cast<int32>(Normalised.X * ResolutionX), ResolutionX - 1);
				const int32 PixelY = FMath::Min(static_cast<int32>(Normalised.Y * ResolutionY), ResolutionY - 1);
				double Farthest = 0.0;
				for (int32 Y = FMath::Max(PixelY - 1, 0); Y <= FMath::Min(PixelY + 1, ResolutionY - 1); ++Y)
				{
					for (int32 X = FMath::Max(PixelX - 1, 0); X <= FMath::Min(PixelX + 1, ResolutionX - 1); ++X)
					{
						Farthest = FMath::Max(Farthest, static_cast<double>(Depth[Y * ResolutionX + X].R));
					}
				}
				const double Distance = CameraInverse.TransformPosition(Point).X;
				if (Distance > Farthest + FMath::Max(20.0, Distance * 0.004)) continue;
			}
			++Visible;
			MinX = FMath::Min(MinX, Normalised.X);
			MinY = FMath::Min(MinY, Normalised.Y);
			MaxX = FMath::Max(MaxX, Normalised.X);
			MaxY = FMath::Max(MaxY, Normalised.Y);
		}

		if (InFrame == 0)
		{
			continue;
		}

		// A few points glimpsed between leaves, or a speck a few pixels wide, is not something to learn from.
		const double VisibleFraction = static_cast<double>(Visible) / FMath::Max(Points.Num(), 1);
		const bool bOccluded = VisibleFraction < 0.04 || Visible < 0.15 * InFrame
			|| (MaxX - MinX) * ResolutionX < 8.0 || (MaxY - MinY) * ResolutionY < 8.0;
		const FVector Centre = Instance.Origin + FVector(0.0, 0.0, RadiusCm * 0.5);

		// The mask polygon is the ground footprint, not the visible outline that the box follows. Projected without the frame test
		// so a footprint hanging off the edge still contributes the part of it that is on screen.
		TArray<FVector2D> MaskNormalised;
		if (OutMaskPixels.Num() > 0)
		{
			MaskNormalised.Reserve(MaskPolygonSteps);
			for (int32 Step = 0; Step < MaskPolygonSteps; ++Step)
			{
				const double Angle = (2.0 * PI * Step) / static_cast<double>(FMath::Max(MaskPolygonSteps, 1));
				const FVector Point(
					Instance.Origin.X + FMath::Cos(Angle) * RadiusCm,
					Instance.Origin.Y + FMath::Sin(Angle) * RadiusCm,
					Instance.Origin.Z);

				FVector2D Normalised;
				if (ProjectToImagePlane(Point, Normalised))
				{
					MaskNormalised.Add(Normalised);
				}
			}
		}

		const double BoxLeft = FMath::Clamp(MinX, 0.0, 1.0);
		const double BoxTop = FMath::Clamp(MinY, 0.0, 1.0);
		const double BoxWidth = FMath::Max(FMath::Clamp(MaxX, 0.0, 1.0) - BoxLeft, 0.0);
		const double BoxHeight = FMath::Max(FMath::Clamp(MaxY, 0.0, 1.0) - BoxTop, 0.0);

		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("instance_id"), Instance.InstanceId);
		Entry->SetStringField(TEXT("disaster_type"), AeroDisasterNames::TypeToName(Instance.DisasterType));
		Entry->SetNumberField(TEXT("label_class_index"), ClassIndex);
		Entry->SetStringField(TEXT("disaster_phase"), AeroDisasterNames::PhaseToName(Instance.Phase));
		Entry->SetNumberField(TEXT("severity"), Instance.Severity);
		Entry->SetNumberField(TEXT("distance_to_camera_cm"), FVector::Dist(CameraLocation, Centre));
		Entry->SetBoolField(TEXT("occluded"), bOccluded);
		Entry->SetNumberField(TEXT("visible_fraction"), VisibleFraction);
		Entry->SetNumberField(TEXT("bbox_x_center"), BoxLeft + BoxWidth * 0.5);
		Entry->SetNumberField(TEXT("bbox_y_center"), BoxTop + BoxHeight * 0.5);
		Entry->SetNumberField(TEXT("bbox_width"), BoxWidth);
		Entry->SetNumberField(TEXT("bbox_height"), BoxHeight);
		if (MaskNormalised.Num() >= 3)
		{
			// The polygon as well as the raster: a consumer that resamples or crops the mask has the exact
			// geometry to re-rasterise it against, instead of the pixel grid it happened to be drawn on.
			TArray<TSharedPtr<FJsonValue>> Polygon;
			Polygon.Reserve(MaskNormalised.Num() * 2);
			for (const FVector2D& Point : MaskNormalised)
			{
				Polygon.Add(MakeShared<FJsonValueNumber>(Point.X));
				Polygon.Add(MakeShared<FJsonValueNumber>(Point.Y));
			}
			Entry->SetArrayField(TEXT("polygon_x_y_normalised"), Polygon);
		}
		Entries.Add(MakeShared<FJsonValueObject>(Entry));

		// Only a hazard the optics can actually reach becomes a label. An occluded one stays in the
		// record so the omission is auditable rather than silent.
		if (!bOccluded && BoxWidth > 0.0 && BoxHeight > 0.0)
		{
				LabelText += FString::Printf(TEXT("%d %.6f %.6f %.6f %.6f\n"),
					ClassIndex,
					BoxLeft + BoxWidth * 0.5,
					BoxTop + BoxHeight * 0.5,
					BoxWidth,
					BoxHeight);
				++VisibleCount;

				// Rasterised from the same polygon the record carries, at the same instant, so the mask and
				// the boxes of one frame are two views of one piece of geometry rather than two estimates.
				if (MaskNormalised.Num() >= 3 && OutMaskSize.X > 0)
				{
					TArray<FVector2D> PixelPoints;
					PixelPoints.Reserve(MaskNormalised.Num());
					for (const FVector2D& Point : MaskNormalised)
					{
						PixelPoints.Add(FVector2D(Point.X * OutMaskSize.X, Point.Y * OutMaskSize.Y));
					}

					RasteriseMaskPolygon(OutMaskPixels, OutMaskSize, PixelPoints,
						static_cast<uint8>(FMath::Clamp(ClassIndex + 1, 1, 255)));
				}
			}
	}

	Record->SetStringField(TEXT("annotation_format"), TEXT("yolo_v1_class_xc_yc_w_h_normalised"));
	Record->SetStringField(TEXT("segmentation_format"), OutMaskPixels.Num() > 0
		? TEXT("polygon_x_y_normalised_plus_mask_png")
		: TEXT("polygon_x_y_normalised"));
	Record->SetStringField(TEXT("occlusion_method"), TEXT("hazard_mesh_points_against_scene_depth"));
	Record->SetNumberField(TEXT("hazards_in_scene"), Instances.Num());
	Record->SetNumberField(TEXT("hazards_in_frame"), Entries.Num());
	Record->SetNumberField(TEXT("hazards_visible"), VisibleCount);
	Record->SetArrayField(TEXT("annotations"), Entries);
	Record->SetStringField(TEXT("label_file"), FPaths::GetCleanFilename(LabelPath));
	return LabelText;
}
