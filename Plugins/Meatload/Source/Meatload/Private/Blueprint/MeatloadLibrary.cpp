#include "Blueprint/MeatloadLibrary.h"

#include "Blueprint/BlueprintReconstruction.h"
#include "Engine/Blueprint.h"

#include "MeatloadCompat.h"
#if MEATLOAD_UE5
#include UE_INLINE_GENERATED_CPP_BY_NAME(MeatloadLibrary)
#endif

bool UMeatloadLibrary::MakeUncookedBlueprintCopy(const FString& SourcePath, const FString& DestPackageName, bool bSave, FString& OutBlueprintPath, FString& OutError)
{
	UClass* SourceClass = UE::Meatload::ResolveBlueprintClass(SourcePath);
	if (!SourceClass)
	{
		OutError = FString::Printf(TEXT("No blueprint class found for '%s'"), *SourcePath);
		return false;
	}

	UBlueprint* NewBlueprint = UE::Meatload::MakeUncookedCopy(SourceClass, DestPackageName, OutError);
	if (!NewBlueprint)
	{
		return false;
	}
	OutBlueprintPath = NewBlueprint->GetPathName();
	return !bSave || UE::Meatload::SaveAssetPackage(NewBlueprint, OutError);
}

bool UMeatloadLibrary::ExportGraphSnapshot(const FString& BlueprintPath, const FString& OutputFile, FString& OutError)
{
	UBlueprint* Blueprint = LoadObject<UBlueprint>(nullptr, *BlueprintPath);
	if (!Blueprint)
	{
		OutError = FString::Printf(TEXT("No uncooked blueprint found at '%s'"), *BlueprintPath);
		return false;
	}
	return UE::Meatload::SaveJsonFile(*UE::Meatload::ExportSnapshot(Blueprint), OutputFile, OutError);
}

bool UMeatloadLibrary::CompareGraphSnapshots(const FString& ExpectedFile, const FString& ActualFile, const FString& ReportFile, FString& OutSummary)
{
	const TSharedPtr<FJsonObject> Expected = UE::Meatload::LoadJsonFile(ExpectedFile, OutSummary);
	if (!Expected)
	{
		return false;
	}
	const TSharedPtr<FJsonObject> Actual = UE::Meatload::LoadJsonFile(ActualFile, OutSummary);
	if (!Actual)
	{
		return false;
	}

	const TSharedRef<FJsonObject> Report = UE::Meatload::CompareSnapshots(*Expected, *Actual, OutSummary);
	FString Error;
	if (!ReportFile.IsEmpty() && !UE::Meatload::SaveJsonFile(*Report, ReportFile, Error))
	{
		OutSummary = Error;
		return false;
	}
	return true;
}
