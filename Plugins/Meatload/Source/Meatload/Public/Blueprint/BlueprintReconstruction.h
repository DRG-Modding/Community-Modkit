// Entry points for rebuilding editable blueprints from cooked classes and for measuring how accurate the rebuild is

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

class UBlueprint;
class UClass;

namespace UE::Meatload
{
	/**
	 * Create an uncooked, editable blueprint at PackageName from a blueprint generated class (normal, widget or anim)
	 * The new package must not exist yet. Returns null and fills OutError on failure. The package is not saved
	 */
	MEATLOAD_API UBlueprint* MakeUncookedCopy(UClass* SourceClass, const FString& PackageName, FString& OutError);

	/** Find a blueprint generated class from a class path, a blueprint asset path or a package path */
	MEATLOAD_API UClass* ResolveBlueprintClass(const FString& Path);

	/** Save an asset's package to its loose file */
	MEATLOAD_API bool SaveAssetPackage(UObject* Asset, FString& OutError);

	/**
	 * Export a canonical snapshot of a blueprint's graphs and structure as JSON
	 * Reroutes and comments are dropped, collapsed graphs are inlined and references to the blueprint's own class become "$Self",
	 * matching what survives cooking
	 */
	MEATLOAD_API TSharedRef<FJsonObject> ExportSnapshot(const UBlueprint* Blueprint);

	/**
	 * Compare an expected snapshot with an actual one and return a report with per graph node, link, default value and macro scores
	 * OutSummary is a one line description of the result
	 */
	MEATLOAD_API TSharedRef<FJsonObject> CompareSnapshots(const FJsonObject& Expected, const FJsonObject& Actual, FString& OutSummary);

	MEATLOAD_API bool SaveJsonFile(const FJsonObject& Json, const FString& Filename, FString& OutError);
	MEATLOAD_API TSharedPtr<FJsonObject> LoadJsonFile(const FString& Filename, FString& OutError);
}
