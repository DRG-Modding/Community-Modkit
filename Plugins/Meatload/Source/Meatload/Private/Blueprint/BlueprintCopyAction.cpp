// Add a new asset action on cooked blueprints to reconstruct them into a new, uncooked, editable sibling blueprint

#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"

#include "Blueprint/BlueprintCopy.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "Blueprint/StructureCopy.h"
#include "Kismet2/KismetEditorUtilities.h"

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "MeatloadCompat.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MeatloadBlueprintCopy"

namespace CompiledBlueprintCopyAction
{
	static bool IsCompiledBlueprintAsset(const FAssetData& AssetData)
	{
		if (!AssetData.IsValid() || !UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags))
		{
			return false;
		}
		return UE::MeatloadCompat::IsAssetClass(AssetData, UBlueprint::StaticClass())
			|| UE::MeatloadCompat::IsAssetClass(AssetData, UBlueprintGeneratedClass::StaticClass());
	}

	static UBlueprintGeneratedClass* ResolveBlueprintClass(const FAssetData& AssetData)
	{
		UObject* Asset = AssetData.GetAsset();
		if (!Asset)
		{
			return nullptr;
		}
		if (UBlueprintGeneratedClass* AsClass = Cast<UBlueprintGeneratedClass>(Asset))
		{
			return AsClass;
		}
		if (UBlueprint* AsBlueprint = Cast<UBlueprint>(Asset))
		{
			return Cast<UBlueprintGeneratedClass>(AsBlueprint->GeneratedClass);
		}
		return nullptr;
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InContext);
		if (SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = SelectedAssets[0];

		UBlueprintGeneratedClass* SourceBPGC = ResolveBlueprintClass(AssetData);
		if (!SourceBPGC)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotABlueprint", "That asset is not a compiled blueprint."));
			return;
		}

		const FString SourcePackageName = AssetData.PackageName.ToString();
		const FString SourceFolder = FPackageName::GetLongPackagePath(SourcePackageName);
		const FString SourceAssetName = FPackageName::GetLongPackageAssetName(SourcePackageName);

		IAssetTools& AssetTools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
		FString UniquePackageName;
		FString UniqueAssetName;
		AssetTools.CreateUniqueAssetName(SourceFolder / (SourceAssetName + TEXT("_Editable")), TEXT(""), UniquePackageName, UniqueAssetName);

		TSharedRef<SDlgPickAssetPath> PickAssetPathWidget = SNew(SDlgPickAssetPath)
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Blueprint Copy"))
			.DefaultAssetPath(FText::FromString(UniquePackageName));

		if (PickAssetPathWidget->ShowModal() != EAppReturnType::Ok)
		{
			return;
		}

		const FString UserPackageName = PickAssetPathWidget->GetFullAssetPath().ToString();
		const FName NewBPName(*FPackageName::GetLongPackageAssetName(UserPackageName));
		if (NewBPName == NAME_None)
		{
			return;
		}

		UPackage* Package = CreatePackage(*UserPackageName);
		if (!Package)
		{
			return;
		}

		FText Error;
		UBlueprint* NewBP = UE::Meatload::CreateBlueprintCopy(SourceBPGC, Package, NewBPName, Error);
		if (!NewBP)
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			return;
		}

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewBP);
		}
	}

	static void RegisterMenuForClass(UClass* AssetClass)
	{
		UToolMenu* Menu = UE::MeatloadCompat::ExtendAssetContextMenu(AssetClass);
		if (!Menu)
		{
			return;
		}

		FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");
		Section.AddDynamicEntry("MeatloadMakeUncookedBlueprintCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
		{
			const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InSection);
			if (SelectedAssets.Num() != 1 || !IsCompiledBlueprintAsset(SelectedAssets[0]))
			{
				return;
			}

			FToolUIAction UIAction;
			UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

			InSection.AddMenuEntry(
				"MakeUncookedBlueprintCopy",
				LOCTEXT("MakeUncookedBlueprintCopy", "Make Uncooked Blueprint Copy"),
				LOCTEXT("MakeUncookedBlueprintCopyTooltip", "Create a new editable, uncooked blueprint that is a sibling of this cooked one (same parent class) with a copy of its component tree, variables, default values, interfaces and functions and events, with their graphs rebuilt from the cooked bytecode."),
				FSlateIcon(MEATLOAD_APP_STYLE_NAME, MEATLOAD_DUPLICATE_ICON),
				UIAction);
		}));
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			RegisterMenuForClass(UBlueprintGeneratedClass::StaticClass());
			RegisterMenuForClass(UBlueprint::StaticClass());
		}));
	});
}

UBlueprint* UE::Meatload::CreateBlueprintCopy(UBlueprintGeneratedClass* SourceClass, UPackage* Package, FName Name, FText& OutError)
{
	if (!SourceClass || !Package || Name == NAME_None)
	{
		OutError = LOCTEXT("BadArguments", "No source class, package or name given.");
		return nullptr;
	}

	UClass* ParentClass = SourceClass->GetSuperClass();
	// Function libraries derive from a class that isn't blueprintable itself
	const bool bFunctionLibrary = ParentClass && ParentClass->IsChildOf(UBlueprintFunctionLibrary::StaticClass());
	if (!ParentClass || (!bFunctionLibrary && !FKismetEditorUtilities::CanCreateBlueprintOfClass(ParentClass)))
	{
		OutError = LOCTEXT("BadParent", "Cannot create a blueprint from this blueprint's parent class.");
		return nullptr;
	}

	UBlueprint* NewBP = Cast<UBlueprint>(
		FKismetEditorUtilities::CreateBlueprint(
			ParentClass, Package, Name, bFunctionLibrary ? BPTYPE_FunctionLibrary : BPTYPE_Normal,
			UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(),
			TEXT("Kismet")));
	if (!NewBP)
	{
		OutError = LOCTEXT("CreateFailed", "Failed to create the blueprint.");
		return nullptr;
	}

	ReconstructStructure(SourceClass, NewBP);
	CompileAndCopyDefaults(SourceClass, NewBP);

	FAssetRegistryModule::AssetCreated(NewBP);
	Package->MarkPackageDirty();
	return NewBP;
}

#undef LOCTEXT_NAMESPACE
