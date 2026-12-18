#include "Blueprint/MeatloadRoundTripCommandlet.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "Blueprint/BlueprintReconstruction.h"
#include "Engine/Blueprint.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "HAL/FileManager.h"
#include "Blueprint/KismetBytecode.h"
#include "Blueprint/ScriptGraphBuilder.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"

#include "MeatloadCompat.h"
#if MEATLOAD_UE5
#include UE_INLINE_GENERATED_CPP_BY_NAME(MeatloadRoundTripCommandlet)
#endif

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadRoundTrip, Log, All);

namespace
{
	const TCHAR* GoldenMarker = TEXT(".roundtrip-golden");
	const TCHAR* OutputMarker = TEXT(".roundtrip-output");
	const TCHAR* ManifestName = TEXT("manifest.json");

	// Writes the parsed bytecode of every function the class declares, for diagnosing rebuild failures
	void DumpBytecode(const UClass* Class, const FString& Filename)
	{
		FString Text;
		for (TFieldIterator<UFunction> FuncIt(Class, EFieldIteratorFlags::ExcludeSuper); FuncIt; ++FuncIt)
		{
			UE::Meatload::FKScript Script;
			FString Error;
			Text += Script.Parse(*FuncIt, Error) ? Script.Dump() : FString::Printf(TEXT("%s\n  parse failed: %s\n"), *FuncIt->GetPathName(), *Error);
			Text += TEXT("\n");
		}
		FFileHelper::SaveStringToFile(Text, *Filename, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	}

	// Empties a generated directory, refusing to touch one that does not carry this tool's marker file
	bool ResetGeneratedDirectory(const FString& Directory, const TCHAR* Marker)
	{
		IFileManager& FileManager = IFileManager::Get();
		if (FileManager.DirectoryExists(*Directory))
		{
			TArray<FString> Entries;
			FileManager.FindFiles(Entries, *(Directory / TEXT("*")), true, true);
			if (Entries.Num() > 0 && !FileManager.FileExists(*(Directory / Marker)))
			{
				UE_LOG(LogMeatloadRoundTrip, Error, TEXT("'%s' is not empty and has no %s marker, refusing to clear it"), *Directory, Marker);
				return false;
			}
			FileManager.DeleteDirectory(*Directory, false, true);
		}
		FileManager.MakeDirectory(*Directory, true);
		return FFileHelper::SaveStringToFile(TEXT(""), *(Directory / Marker));
	}

	FString FormatRatio(const FJsonObject& Totals, const TCHAR* Matched, const TCHAR* Expected)
	{
		return FString::Printf(TEXT("%d/%d"), (int32)Totals.GetNumberField(Matched), (int32)Totals.GetNumberField(Expected));
	}
}

UMeatloadRoundTripCommandlet::UMeatloadRoundTripCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 UMeatloadRoundTripCommandlet::Main(const FString& Params)
{
	if (FParse::Param(*Params, TEXT("Snapshot")))
	{
		return RunSnapshot(Params);
	}
	if (FParse::Param(*Params, TEXT("Verify")))
	{
		return RunVerify(Params);
	}
	if (FParse::Param(*Params, TEXT("Dump")))
	{
		return RunDump(Params);
	}
	UE_LOG(LogMeatloadRoundTrip, Error, TEXT("Pass -Dump -Name=<asset name> -Out=<dir>, or -Snapshot -Path=<package path> -Out=<dir>, or -Verify -Golden=<dir> -OutPath=<package path> -Report=<dir> [-NoSave]"));
	return 1;
}

int32 UMeatloadRoundTripCommandlet::RunSnapshot(const FString& Params)
{
	FString RootPath;
	FString OutDir;
	if (!FParse::Value(*Params, TEXT("Path="), RootPath) || !FParse::Value(*Params, TEXT("Out="), OutDir))
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("-Snapshot needs -Path=<package path> and -Out=<dir>"));
		return 1;
	}
	RootPath.RemoveFromEnd(TEXT("/"));
	OutDir = FPaths::ConvertRelativePathToFull(OutDir);
	if (!ResetGeneratedDirectory(OutDir, GoldenMarker))
	{
		return 1;
	}

	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	AssetRegistry.ScanPathsSynchronous({ RootPath }, true);

	FARFilter Filter;
	Filter.PackagePaths.Add(*RootPath);
	Filter.bRecursivePaths = true;
#if MEATLOAD_UE5
	Filter.ClassPaths.Add(UBlueprint::StaticClass()->GetClassPathName());
#else
	Filter.ClassNames.Add(UBlueprint::StaticClass()->GetFName());
#endif
	Filter.bRecursiveClasses = true;
	TArray<FAssetData> Assets;
	AssetRegistry.GetAssets(Filter, Assets);
	Assets.Sort([](const FAssetData& A, const FAssetData& B) { return A.PackageName.LexicalLess(B.PackageName); });

	int32 Failures = 0;
	TArray<TSharedPtr<FJsonValue>> Entries;
	for (const FAssetData& Asset : Assets)
	{
		UBlueprint* Blueprint = Cast<UBlueprint>(Asset.GetAsset());
		if (!Blueprint || !Blueprint->GeneratedClass)
		{
			UE_LOG(LogMeatloadRoundTrip, Error, TEXT("Failed to load blueprint '%s'"), *UE::MeatloadCompat::GetObjectPathString(Asset));
			++Failures;
			continue;
		}

		const FString PackageName = Asset.PackageName.ToString();
		const FString Relative = PackageName.RightChop(RootPath.Len() + 1);
		const FString File = Relative + TEXT(".json");
		FString Error;
		if (!UE::Meatload::SaveJsonFile(*UE::Meatload::ExportSnapshot(Blueprint), OutDir / File, Error))
		{
			UE_LOG(LogMeatloadRoundTrip, Error, TEXT("%s"), *Error);
			++Failures;
			continue;
		}

		TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("Blueprint"), Blueprint->GetPathName());
		Entry->SetStringField(TEXT("GeneratedClass"), Blueprint->GeneratedClass->GetPathName());
		Entry->SetStringField(TEXT("Relative"), Relative);
		Entry->SetStringField(TEXT("File"), File);
		Entries.Add(MakeShared<FJsonValueObject>(Entry));
		UE_LOG(LogMeatloadRoundTrip, Display, TEXT("Snapshot %s"), *PackageName);
	}

	TSharedRef<FJsonObject> Manifest = MakeShared<FJsonObject>();
	Manifest->SetStringField(TEXT("Root"), RootPath);
	Manifest->SetArrayField(TEXT("Blueprints"), Entries);
	FString Error;
	if (!UE::Meatload::SaveJsonFile(*Manifest, OutDir / ManifestName, Error))
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("%s"), *Error);
		return 1;
	}

	UE_LOG(LogMeatloadRoundTrip, Display, TEXT("Wrote %d snapshot(s) to '%s', %d failure(s)"), Entries.Num(), *OutDir, Failures);
	return Failures > 0 ? 1 : 0;
}

int32 UMeatloadRoundTripCommandlet::RunVerify(const FString& Params)
{
	FString GoldenDir;
	FString OutPath;
	FString ReportDir;
	if (!FParse::Value(*Params, TEXT("Golden="), GoldenDir) || !FParse::Value(*Params, TEXT("OutPath="), OutPath) || !FParse::Value(*Params, TEXT("Report="), ReportDir))
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("-Verify needs -Golden=<dir>, -OutPath=<package path> and -Report=<dir>"));
		return 1;
	}
	const bool bSave = !FParse::Param(*Params, TEXT("NoSave"));
	GoldenDir = FPaths::ConvertRelativePathToFull(GoldenDir);
	ReportDir = FPaths::ConvertRelativePathToFull(ReportDir);
	OutPath.RemoveFromEnd(TEXT("/"));

	FString Error;
	const TSharedPtr<FJsonObject> Manifest = UE::Meatload::LoadJsonFile(GoldenDir / ManifestName, Error);
	if (!Manifest)
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("%s"), *Error);
		return 1;
	}

	FString OutDirOnDisk;
	if (!FPackageName::TryConvertLongPackageNameToFilename(OutPath + TEXT("/"), OutDirOnDisk))
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("'%s' is not a mounted package path"), *OutPath);
		return 1;
	}
	OutDirOnDisk = FPaths::ConvertRelativePathToFull(OutDirOnDisk);
	if (!ResetGeneratedDirectory(ReportDir, OutputMarker) || !ResetGeneratedDirectory(OutDirOnDisk, OutputMarker))
	{
		return 1;
	}

	int32 Failures = 0;
	TArray<TSharedPtr<FJsonValue>> Results;
	TArray<FString> TableRows;
	for (const TSharedPtr<FJsonValue>& EntryValue : Manifest->GetArrayField(TEXT("Blueprints")))
	{
		const TSharedPtr<FJsonObject> Entry = EntryValue->AsObject();
		const FString Relative = Entry->GetStringField(TEXT("Relative"));
		const FString ClassPath = Entry->GetStringField(TEXT("GeneratedClass"));

		TSharedRef<FJsonObject> Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("Relative"), Relative);
		Result->SetStringField(TEXT("SourceClass"), ClassPath);
		Results.Add(MakeShared<FJsonValueObject>(Result));

		UClass* SourceClass = LoadObject<UClass>(nullptr, *ClassPath);
		if (!SourceClass)
		{
			Result->SetStringField(TEXT("Error"), TEXT("Failed to load the cooked class"));
			TableRows.Add(FString::Printf(TEXT("| %s | load failed | | | | | | | |"), *Relative));
			UE_LOG(LogMeatloadRoundTrip, Error, TEXT("Failed to load '%s'"), *ClassPath);
			++Failures;
			continue;
		}

		// An uncooked source shadowing the cooked one means the test is not measuring a rebuild
		const bool bCooked = SourceClass->GetPackage()->HasAnyPackageFlags(PKG_Cooked | PKG_FilterEditorOnly);
		Result->SetBoolField(TEXT("SourceCooked"), bCooked);
		if (!bCooked)
		{
			UE_LOG(LogMeatloadRoundTrip, Warning, TEXT("'%s' loaded from an uncooked package"), *ClassPath);
		}

		DumpBytecode(SourceClass, ReportDir / Relative + TEXT(".bytecode.txt"));

		const FString NewPackageName = OutPath / Relative;
		UBlueprint* NewBlueprint = UE::Meatload::MakeUncookedCopy(SourceClass, NewPackageName, Error);
		if (!NewBlueprint)
		{
			Result->SetStringField(TEXT("Error"), Error);
			TableRows.Add(FString::Printf(TEXT("| %s | %s | copy failed | | | | | | |"), *Relative, bCooked ? TEXT("yes") : TEXT("NO")));
			UE_LOG(LogMeatloadRoundTrip, Error, TEXT("Failed to rebuild '%s': %s"), *ClassPath, *Error);
			++Failures;
			continue;
		}

		const UE::Meatload::FRebuildResult& Rebuild = UE::Meatload::GetLastRebuildResult();
		TArray<TSharedPtr<FJsonValue>> RebuildWarnings;
		for (const FString& Warning : Rebuild.Warnings)
		{
			RebuildWarnings.Add(MakeShared<FJsonValueString>(Warning));
		}
		Result->SetNumberField(TEXT("RebuiltGraphs"), Rebuild.Graphs);
		Result->SetNumberField(TEXT("RebuiltNodes"), Rebuild.Nodes);
		Result->SetNumberField(TEXT("RebuiltMacros"), Rebuild.Macros);
		Result->SetArrayField(TEXT("RebuildWarnings"), RebuildWarnings);

		// Compile again with a results log, since copying leaves the blueprint marked as modified
		FCompilerResultsLog CompileResults;
		CompileResults.SetSourcePath(NewBlueprint->GetPathName());
		FKismetEditorUtilities::CompileBlueprint(NewBlueprint, EBlueprintCompileOptions::SkipGarbageCollection, &CompileResults);
		const FString Status = CompileResults.NumErrors > 0 ? FString::Printf(TEXT("%d errors"), CompileResults.NumErrors)
			: CompileResults.NumWarnings > 0 ? FString::Printf(TEXT("%d warnings"), CompileResults.NumWarnings)
			: FString(TEXT("OK"));
		Result->SetNumberField(TEXT("CompileErrors"), CompileResults.NumErrors);
		Result->SetNumberField(TEXT("CompileWarnings"), CompileResults.NumWarnings);
		Result->SetStringField(TEXT("Blueprint"), NewBlueprint->GetPathName());
		Result->SetStringField(TEXT("Compile"), Status);
		TArray<TSharedPtr<FJsonValue>> CompileMessages;
		for (const TSharedRef<FTokenizedMessage>& Message : CompileResults.Messages)
		{
			if (Message->GetSeverity() <= EMessageSeverity::Warning)
			{
				CompileMessages.Add(MakeShared<FJsonValueString>(Message->ToText().ToString()));
			}
		}
		Result->SetArrayField(TEXT("CompileMessages"), CompileMessages);
		if (bSave && !UE::Meatload::SaveAssetPackage(NewBlueprint, Error))
		{
			UE_LOG(LogMeatloadRoundTrip, Warning, TEXT("%s"), *Error);
		}

		const TSharedRef<FJsonObject> Actual = UE::Meatload::ExportSnapshot(NewBlueprint);
		UE::Meatload::SaveJsonFile(*Actual, ReportDir / Relative + TEXT(".actual.json"), Error);

		const TSharedPtr<FJsonObject> Expected = UE::Meatload::LoadJsonFile(GoldenDir / Entry->GetStringField(TEXT("File")), Error);
		if (!Expected)
		{
			Result->SetStringField(TEXT("Error"), Error);
			++Failures;
			continue;
		}

		FString Summary;
		const TSharedRef<FJsonObject> Report = UE::Meatload::CompareSnapshots(*Expected, *Actual, Summary);
		UE::Meatload::SaveJsonFile(*Report, ReportDir / Relative + TEXT(".report.json"), Error);

		const TSharedPtr<FJsonObject> Totals = Report->GetObjectField(TEXT("Totals"));
		Result->SetObjectField(TEXT("Totals"), Totals);
		Result->SetStringField(TEXT("Summary"), Summary);
		TableRows.Add(FString::Printf(TEXT("| %s | %s | %s | %s | %s | %s | %s | %d | %d | %.3f |"),
			*Relative, bCooked ? TEXT("yes") : TEXT("NO"), *Status,
			*FormatRatio(*Totals, TEXT("MatchedNodes"), TEXT("ExpectedNodes")),
			*FormatRatio(*Totals, TEXT("MatchedLinks"), TEXT("ExpectedLinks")),
			*FormatRatio(*Totals, TEXT("MatchedDefaults"), TEXT("CheckedDefaults")),
			*FormatRatio(*Totals, TEXT("MatchedMacros"), TEXT("ExpectedMacros")),
			(int32)Totals->GetNumberField(TEXT("StructureMismatches")),
			(int32)Totals->GetNumberField(TEXT("LayoutViolations")),
			Totals->GetNumberField(TEXT("Score"))));
		UE_LOG(LogMeatloadRoundTrip, Display, TEXT("%s [%s, compile %s]: %s"), *Relative, bCooked ? TEXT("cooked") : TEXT("NOT COOKED"), *Status, *Summary);
	}

	TSharedRef<FJsonObject> SummaryJson = MakeShared<FJsonObject>();
	SummaryJson->SetStringField(TEXT("Golden"), GoldenDir);
	SummaryJson->SetStringField(TEXT("OutPath"), OutPath);
	SummaryJson->SetNumberField(TEXT("Failures"), Failures);
	SummaryJson->SetArrayField(TEXT("Results"), Results);
	UE::Meatload::SaveJsonFile(*SummaryJson, ReportDir / TEXT("summary.json"), Error);

	FString Markdown = TEXT("| Blueprint | Cooked | Compile | Nodes | Links | Defaults | Macros | Structure | Layout | Score |\n|---|---|---|---|---|---|---|---|---|---|\n");
	Markdown += FString::Join(TableRows, TEXT("\n")) + TEXT("\n");
	FFileHelper::SaveStringToFile(Markdown, *(ReportDir / TEXT("summary.md")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);

	UE_LOG(LogMeatloadRoundTrip, Display, TEXT("Verified %d blueprint(s), %d failure(s). Report in '%s'"), Results.Num(), Failures, *ReportDir);
	return Failures > 0 ? 1 : 0;
}

// Bytecode of one cooked blueprint and the problems its rebuilt copy reports, for diagnosing game blueprints
int32 UMeatloadRoundTripCommandlet::RunDump(const FString& Params)
{
	FString AssetName;
	FString OutDir;
	if (!FParse::Value(*Params, TEXT("Name="), AssetName) || !FParse::Value(*Params, TEXT("Out="), OutDir))
	{
		UE_LOG(LogMeatloadRoundTrip, Error, TEXT("Pass -Dump -Name=<asset name> -Out=<dir>"));
		return 1;
	}
	IAssetRegistry& AssetRegistry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	AssetRegistry.SearchAllAssets(true);
	TArray<FAssetData> Assets;
	AssetRegistry.GetAllAssets(Assets);
	int32 Dumped = 0;
	for (const FAssetData& Asset : Assets)
	{
		if (Asset.AssetName.ToString() != AssetName)
		{
			continue;
		}
		UObject* Object = Asset.GetAsset();
		UBlueprintGeneratedClass* SourceClass = Cast<UBlueprintGeneratedClass>(Object);
		if (const UBlueprint* Blueprint = Cast<UBlueprint>(Object))
		{
			SourceClass = Cast<UBlueprintGeneratedClass>(Blueprint->GeneratedClass);
		}
		if (!SourceClass)
		{
			SourceClass = LoadObject<UBlueprintGeneratedClass>(nullptr, *(UE::MeatloadCompat::GetObjectPathString(Asset) + TEXT("_C")));
		}
		if (!SourceClass)
		{
			continue;
		}
		DumpBytecode(SourceClass, OutDir / AssetName + TEXT(".bytecode.txt"));
		FString Error;
		UBlueprint* Copy = UE::Meatload::MakeUncookedCopy(SourceClass, TEXT("/Game/_DumpOut/") + AssetName, Error);
		TArray<FString> Lines = { FString::Printf(TEXT("Source: %s"), *SourceClass->GetPathName()), Error };
		if (Copy)
		{
			Lines.Append(UE::Meatload::GetLastRebuildResult().Warnings);
			FCompilerResultsLog Results;
			FKismetEditorUtilities::CompileBlueprint(Copy, EBlueprintCompileOptions::SkipGarbageCollection, &Results);
			for (const TSharedRef<FTokenizedMessage>& Message : Results.Messages)
			{
				Lines.Add(Message->ToText().ToString());
			}
			const TSharedRef<FJsonObject> Snapshot = UE::Meatload::ExportSnapshot(Copy);
			UE::Meatload::SaveJsonFile(*Snapshot, OutDir / AssetName + TEXT(".actual.json"), Error);

			// Spawn the copy in an initialized preview world, as the blueprint editor's viewport does
			UClass* CopyClass = Copy->GeneratedClass;
			if (FParse::Param(*Params, TEXT("Spawn")) && CopyClass && CopyClass->IsChildOf<AActor>())
			{
				UWorld* World = UWorld::CreateWorld(EWorldType::EditorPreview, false);
				GEngine->CreateNewWorldContext(EWorldType::EditorPreview).SetCurrentWorld(World);
				World->InitializeActorsForPlay(FURL());
				const AActor* Actor = World->SpawnActor(CopyClass);
				Lines.Add(FString::Printf(TEXT("Spawn: %s"), Actor ? *Actor->GetName() : TEXT("failed")));
				GEngine->DestroyWorldContext(World);
				World->DestroyWorld(false);
			}
		}
		FFileHelper::SaveStringArrayToFile(Lines, *(OutDir / AssetName + TEXT(".compile.txt")));
		++Dumped;
	}
	UE_LOG(LogMeatloadRoundTrip, Display, TEXT("Dumped %d blueprint(s) named '%s' to '%s'"), Dumped, *AssetName, *OutDir);
	return Dumped > 0 ? 0 : 1;
}
