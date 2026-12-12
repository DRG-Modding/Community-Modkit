// Editor scripting access to uncooked blueprint copies and graph snapshots

#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"

#include "MeatloadLibrary.generated.h"

UCLASS(MinimalAPI)
class UMeatloadLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	/**
	 * Create an uncooked, editable blueprint at DestPackageName from a cooked blueprint, widget or anim blueprint class
	 * SourcePath can be the class path, the blueprint asset path or the package path
	 */
	UFUNCTION(BlueprintCallable, Category = "Meatload")
	static MEATLOAD_API bool MakeUncookedBlueprintCopy(const FString& SourcePath, const FString& DestPackageName, bool bSave, FString& OutBlueprintPath, FString& OutError);

	/** Write a canonical JSON snapshot of an uncooked blueprint's graphs and structure to OutputFile */
	UFUNCTION(BlueprintCallable, Category = "Meatload")
	static MEATLOAD_API bool ExportGraphSnapshot(const FString& BlueprintPath, const FString& OutputFile, FString& OutError);

	/** Compare two snapshot files, write the JSON report to ReportFile when it is not empty, and return a one line summary */
	UFUNCTION(BlueprintCallable, Category = "Meatload")
	static MEATLOAD_API bool CompareGraphSnapshots(const FString& ExpectedFile, const FString& ActualFile, const FString& ReportFile, FString& OutSummary);
};
