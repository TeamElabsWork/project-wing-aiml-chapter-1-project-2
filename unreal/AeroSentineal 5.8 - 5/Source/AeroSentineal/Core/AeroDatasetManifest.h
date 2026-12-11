// Copyright AeroSentinel. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Core/AeroTypes.h"

class UWorld;

/**
 * Run-level dataset provenance, plus the one label taxonomy everything else indexes into.
 *
 * A record describes itself, but it cannot describe the transform that produced its coordinates, the
 * seed that produced its hazards, or the layout its siblings were written to. That is what a manifest
 * is for, and its absence is exactly why two runs captured against different level origins became
 * indistinguishable once their folders were unzipped side by side.
 *
 * One manifest is written per run id, at <DatasetRoot>/<RunId>/manifest.json - above the per-sensor
 * folders rather than inside one of them, so it is the first thing found when a dataset is opened.
 * It declares only folders that the writer actually creates; a declared-but-absent folder is a lie a
 * consumer cannot detect.
 */
namespace AeroDataset
{
	/** Version of the scenario physics and truth semantics stamped into each dataset record. */
	AEROSENTINEAL_API FString GetScenarioEngineVersion();

	/** Version of the label taxonomy below. Changing a class name or an index changes this string. */
	AEROSENTINEAL_API FString GetLabelTaxonomyVersion();

	/** Number of label classes; class indices are 0..Count-1. */
	AEROSENTINEAL_API int32 GetLabelClassCount();

	/** Frozen class name for an index, or an empty string when the index is out of range. */
	AEROSENTINEAL_API FString GetLabelClassName(int32 ClassIndex);

	/**
	 * YOLO class index for a hazard family, or INDEX_NONE when the family is not a label class
	 * (None). Spelled out rather than reflected: a class index is part of the dataset schema and must
	 * not shift because an enum entry was reordered.
	 */
	AEROSENTINEAL_API int32 GetLabelClassIndex(EAeroDisasterType Type);

	/**
	 * Writes <DatasetRoot>/<RunId>/manifest.json for the world's current run.
	 * Returns the path written, or an empty string when the world has no run to describe.
	 */
	AEROSENTINEAL_API FString WriteRunManifest(const UWorld* World);
}
