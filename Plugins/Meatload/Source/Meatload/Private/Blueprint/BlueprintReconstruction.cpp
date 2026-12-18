// Dispatches uncooked blueprint copies to the copy function for each kind of blueprint generated class

#include "Blueprint/BlueprintReconstruction.h"

#include "Animation/AnimBlueprintGeneratedClass.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/BlueprintCopy.h"
#include "Blueprint/WidgetCopy.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "HAL/FileManager.h"
#include "MeatloadCompat.h"
#include "Misc/FeedbackContext.h"
#if MEATLOAD_UE5
#include "IO/IoChunkId.h"
#include "IO/IoDispatcher.h"
#include "IO/PackageId.h"
#endif
#include "Blueprint/StructureCopy.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "Policies/PrettyJsonPrintPolicy.h"
#include "Blueprint/ScriptGraphBuilder.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

DEFINE_LOG_CATEGORY_STATIC(LogMeatload, Log, All);

namespace UE::Meatload
{
	static FRebuildResult LastRebuildResult;

	const FRebuildResult& GetLastRebuildResult()
	{
		return LastRebuildResult;
	}

	void RebuildGraphsOfCopy(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP)
	{
		LastRebuildResult = RebuildGraphs(SourceClass, NewBP);
	}
}

namespace UE::Meatload
{
namespace
{
	// In memory, as a loose file on disk right now, or in a mounted IoStore container
	bool PackageExists(const FString& PackageName)
	{
		if (FindPackage(nullptr, *PackageName))
		{
			return true;
		}
		IFileManager& FileManager = IFileManager::Get();
		if (FileManager.FileExists(*FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension()))
			|| FileManager.FileExists(*FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetMapPackageExtension())))
		{
			return true;
		}
#if MEATLOAD_UE5
		return FIoDispatcher::IsInitialized()
			&& FIoDispatcher::Get().DoesChunkExist(CreatePackageDataChunkId(FPackageId::FromName(FName(*PackageName))));
#else
		// UE4 cooked content comes from legacy paks, which the FileExists checks above already see
		return false;
#endif
	}
}

UBlueprint* MakeUncookedCopy(UClass* SourceClass, const FString& PackageName, FString& OutError)
{
	UBlueprintGeneratedClass* SourceBPGC = Cast<UBlueprintGeneratedClass>(SourceClass);
	if (!SourceBPGC)
	{
		OutError = FString::Printf(TEXT("'%s' is not a blueprint generated class"), SourceClass ? *SourceClass->GetPathName() : TEXT("None"));
		return nullptr;
	}

	FText PackageError;
	if (!FPackageName::IsValidLongPackageName(PackageName, false, &PackageError))
	{
		OutError = FString::Printf(TEXT("'%s' is not a valid package name: %s"), *PackageName, *PackageError.ToString());
		return nullptr;
	}
	if (PackageExists(PackageName))
	{
		OutError = FString::Printf(TEXT("Package '%s' already exists"), *PackageName);
		return nullptr;
	}

	UPackage* Package = CreatePackage(*PackageName);
	const FName AssetName(*FPackageName::GetLongPackageAssetName(PackageName));

	FText Error;
	UBlueprint* NewBlueprint = nullptr;
	if (UWidgetBlueprintGeneratedClass* WidgetClass = Cast<UWidgetBlueprintGeneratedClass>(SourceBPGC))
	{
		NewBlueprint = UE::Meatload::CreateWidgetBlueprintCopy(WidgetClass, Package, AssetName, Error);
	}
	else if (UAnimBlueprintGeneratedClass* AnimClass = Cast<UAnimBlueprintGeneratedClass>(SourceBPGC))
	{
		NewBlueprint = UE::Meatload::CreateAnimBlueprintCopy(AnimClass, Package, AssetName, Error);
	}
	else
	{
		NewBlueprint = UE::Meatload::CreateBlueprintCopy(SourceBPGC, Package, AssetName, Error);
	}

	if (!NewBlueprint)
	{
		OutError = Error.ToString();
		return nullptr;
	}
	return NewBlueprint;
}

UClass* ResolveBlueprintClass(const FString& Path)
{
	if (Path.IsEmpty())
	{
		return nullptr;
	}

	// A class path, or an object path that names the blueprint asset
	if (UObject* Object = StaticLoadObject(UObject::StaticClass(), nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet))
	{
		if (UClass* AsClass = Cast<UClass>(Object))
		{
			return AsClass;
		}
		if (UBlueprint* AsBlueprint = Cast<UBlueprint>(Object))
		{
			return AsBlueprint->GeneratedClass;
		}
	}

	// A package path, or an asset path without the class suffix. Cooked packages only hold the generated class
	FString PackageName = Path;
	FString AssetName;
	if (!Path.Split(TEXT("."), &PackageName, &AssetName))
	{
		AssetName = FPackageName::GetLongPackageAssetName(PackageName);
	}
	const FString ClassPath = FString::Printf(TEXT("%s.%s_C"), *PackageName, *AssetName);
	if (ClassPath != Path)
	{
		return LoadObject<UClass>(nullptr, *ClassPath, nullptr, LOAD_NoWarn | LOAD_Quiet);
	}
	return nullptr;
}

bool SaveAssetPackage(UObject* Asset, FString& OutError)
{
	UPackage* Package = Asset ? Asset->GetPackage() : nullptr;
	if (!Package)
	{
		OutError = TEXT("No asset to save");
		return false;
	}

	const FString Filename = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
#if MEATLOAD_UE5
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	Args.Error = GWarn;
	if (!UPackage::SavePackage(Package, Asset, *Filename, Args))
#else
	if (!UPackage::SavePackage(Package, Asset, RF_Public | RF_Standalone, *Filename, GWarn))
#endif
	{
		OutError = FString::Printf(TEXT("Failed to save '%s' to '%s'"), *Package->GetName(), *Filename);
		return false;
	}
	return true;
}

bool SaveJsonFile(const FJsonObject& Json, const FString& Filename, FString& OutError)
{
	FString Text;
	TSharedRef<TJsonWriter<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>> Writer = TJsonWriterFactory<TCHAR, TPrettyJsonPrintPolicy<TCHAR>>::Create(&Text);
	if (!FJsonSerializer::Serialize(MakeShared<FJsonObject>(Json), Writer))
	{
		OutError = FString::Printf(TEXT("Failed to serialize JSON for '%s'"), *Filename);
		return false;
	}
	IFileManager::Get().MakeDirectory(*FPaths::GetPath(Filename), true);
	if (!FFileHelper::SaveStringToFile(Text, *Filename, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		OutError = FString::Printf(TEXT("Failed to write '%s'"), *Filename);
		return false;
	}
	return true;
}

TSharedPtr<FJsonObject> LoadJsonFile(const FString& Filename, FString& OutError)
{
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, *Filename))
	{
		OutError = FString::Printf(TEXT("Failed to read '%s'"), *Filename);
		return nullptr;
	}
	TSharedPtr<FJsonObject> Json;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<TCHAR>::Create(Text), Json) || !Json.IsValid())
	{
		OutError = FString::Printf(TEXT("'%s' is not valid JSON"), *Filename);
		return nullptr;
	}
	return Json;
}
}
