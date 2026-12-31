// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include <atomic>

#include "CoreMinimal.h"
#include "Sensors/AeroSensorComponent.h"
#include "AeroRgbCameraComponent.generated.h"

class USceneCaptureComponent2D;
class UTextureRenderTarget2D;
class FImageWriteTask;

/**
 * The visible-light camera.
 *
 * Renders through a SceneCapture2D into a render target and writes each sample to
 * <DatasetRoot>/RGB/<DroneId>/ as a PNG named after the simulated UTC timestamp, so a frame on disk
 * can be matched to a telemetry row without reading any index.
 *
 * CaptureScene() is called synchronously on the clock tick: at simulation time T the image must be
 * the image of frame T, and a deferred capture would land on a later frame once the airframe has
 * already moved.
 *
 * Pixel readback runs on the render thread. ImageWriteQueue encodes the PNG and publishes its
 * annotation after the image is complete. At most two exports per camera may be in flight.
 */
UCLASS(ClassGroup = (Aero), meta = (BlueprintSpawnableComponent))
class AEROSENTINEAL_API UAeroRgbCameraComponent : public UAeroSensorComponent
{
	GENERATED_BODY()

public:
	UAeroRgbCameraComponent();

	virtual void BeginPlay() override;

	UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "Aero|Sensor")
	TObjectPtr<USceneCaptureComponent2D> SceneCapture;

	UPROPERTY(BlueprintReadOnly, Category = "Aero|Sensor")
	TObjectPtr<UTextureRenderTarget2D> RenderTarget;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "64", ClampMax = "4096"))
	int32 ResolutionX = 640;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "64", ClampMax = "4096"))
	int32 ResolutionY = 480;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "10.0", ClampMax = "170.0"))
	float FOVAngle = 60.0f;

	/** Write each captured frame to disk. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	bool bWriteFramesToDisk = true;

	/**
	 * Write a JSON annotation beside each frame: pose in both world and WGS84 space, camera intrinsics,
	 * sim timestamp and drone context.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	bool bWriteAnnotations = true;

	/**
	 * Write a YOLO label file beside each frame: one row per hazard visible in that view, using the class
	 * indices the run manifest declares. An empty file is a verified negative, not a lost label.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	bool bWriteYoloLabels = true;

	/**
	 * Write a semantic-segmentation mask beside each frame: one grayscale PNG where 0 is background and a
	 * pixel value of (label class index + 1) marks that hazard's projected ground footprint.
	 *
	 * Colour is not used as the carrier because an 8-bit index survives every encoder and every
	 * resampling step unchanged, and because it is the representation a segmentation trainer reads.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor")
	bool bWriteSegmentationMasks = true;

	/** How many points a footprint polygon is sampled at before it is rasterised into the mask. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Aero|Sensor", meta = (ClampMin = "8", ClampMax = "128"))
	int32 MaskPolygonSteps = 24;

	UFUNCTION(BlueprintPure, Category = "Aero|Sensor")
	UTextureRenderTarget2D* GetRenderTarget() const { return RenderTarget; }

protected:
	/** Mean brightness, 0-1 on the display scale, of the last frame that was read back. Written by the render thread. */
	TSharedRef<std::atomic<float>> LastBrightness = MakeShared<std::atomic<float>>(-1.0f);

	/** Exposure in stops: set from the light of the hour and the weather, plus a small correction from the last pictures. */
	float ExposureStops = 0.0f;
	float ExposureCorrection = 0.0f;

	virtual void CaptureSample(double SimulationSeconds) override;

	/** Configure the image worker using settings copied at capture time. */
	virtual void ConfigureFrame(FImageWriteTask& Image) const;

	/** Subclasses add their own measurement block to the frame record. */
	virtual void AddSensorFields(TSharedRef<class FJsonObject> Root, double SimulationSeconds) const {}

	/**
	 * Project every live hazard into this camera's image plane and attach the result to the record.
	 *
	 * Returns the YOLO body of the label file. Runs synchronously at capture time, against the same
	 * instant the frame is rendered, so a box can never describe a later pose than its image: the
	 * capture context travels inside the record instead of being re-read when the readback lands.
	 *
	 * Also rasterises the visible footprints into OutMaskPixels, a MaskSize image of label class indices
	 * offset by one so zero is background. Built in the same pass as the boxes, from the same projected
	 * points, so the two annotations of one frame cannot describe different geometry.
	 */
	FString BuildImageAnnotations(TSharedRef<class FJsonObject> Record, const FString& LabelPath,
		TArray64<FColor>& OutMaskPixels, FIntPoint& OutMaskSize) const;

	/** Pinhole projection of a world point to normalised image space. False when outside the frame. */
	bool ProjectToImage(const FVector& WorldPoint, FVector2D& OutNormalised) const;

	/**
	 * Same projection without the frame test: false only when the point is at or behind the near plane.
	 * A footprint that runs off the edge of the image still has to produce a polygon to clip against it.
	 */
	bool ProjectToImagePlane(const FVector& WorldPoint, FVector2D& OutNormalised) const;

	/** Scanline-fill one convex-or-concave polygon into the mask, in image pixels. */
	static void RasteriseMaskPolygon(TArray64<FColor>& Mask, const FIntPoint& MaskSize,
		const TArray<FVector2D>& PixelPoints, uint8 Value);

private:
	/** Distance along the optical axis to whatever each pixel shows, for the frame just captured. */
	bool ReadSceneDepth(TArray<FLinearColor>& OutDepth) const;

	/** Same view as SceneCapture, but holding scene depth. It decides which parts of a hazard are visible. */
	UPROPERTY()
	TObjectPtr<USceneCaptureComponent2D> DepthCapture;

	UPROPERTY()
	TObjectPtr<UTextureRenderTarget2D> DepthTarget;

	TArray<TWeakPtr<FImageWriteTask>> PendingImages;
};
