// Add a new asset action on cooked widget bps to copy their widget tree and animations into a new, uncooked widget bp

#include "WidgetBlueprint.h"
#include "Blueprint/WidgetBlueprintGeneratedClass.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Widget.h"
#include "Animation/WidgetAnimation.h"

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Blueprint/WidgetCopy.h"
#include "Blueprint/StructureCopy.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "MeatloadCompat.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MeatloadWidgetCopy"

namespace CompiledWidgetCopyAction
{
	static bool IsCompiledWidgetAsset(const FAssetData& AssetData)
	{
		if (!AssetData.IsValid() || !UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags))
		{
			return false;
		}
		return UE::MeatloadCompat::IsAssetClass(AssetData, UWidgetBlueprint::StaticClass())
			|| UE::MeatloadCompat::IsAssetClass(AssetData, UWidgetBlueprintGeneratedClass::StaticClass());
	}

	static UWidgetBlueprintGeneratedClass* ResolveWidgetClass(const FAssetData& AssetData)
	{
		UObject* Asset = AssetData.GetAsset();
		if (!Asset)
		{
			return nullptr;
		}
		if (UWidgetBlueprintGeneratedClass* AsClass = Cast<UWidgetBlueprintGeneratedClass>(Asset))
		{
			return AsClass;
		}
		if (UBlueprint* AsBlueprint = Cast<UBlueprint>(Asset))
		{
			return Cast<UWidgetBlueprintGeneratedClass>(AsBlueprint->GeneratedClass);
		}
		return nullptr;
	}

	// The class whose widget tree this widget renders: itself if it owns a tree, otherwise the inherited owning class
	static UWidgetBlueprintGeneratedClass* ResolveTreeOwner(UWidgetBlueprintGeneratedClass* WidgetClass)
	{
		if (UWidgetTree* OwnTree = WidgetClass->GetWidgetTreeArchetype())
		{
			if (OwnTree->RootWidget)
			{
				return WidgetClass;
			}
		}
		if (UWidgetBlueprintGeneratedClass* OwningClass = WidgetClass->FindWidgetTreeOwningClass())
		{
			return OwningClass;
		}
		return WidgetClass;
	}

	// Copies the widget tree + animations, returning the names they generate properties for
	static TSet<FName> CopyTreeAndAnimations(UWidgetBlueprintGeneratedClass* TreeOwner, UWidgetBlueprint* NewWidgetBP)
	{
		TSet<FName> GeneratedNames;
		const EObjectFlags TemplateFlags = RF_ArchetypeObject | RF_DefaultSubObject | RF_Public;

		if (UWidgetTree* OldTree = NewWidgetBP->WidgetTree)
		{
			OldTree->Rename(nullptr, GetTransientPackage(),
				REN_DontCreateRedirectors | REN_DoNotDirty | REN_NonTransactional);
		}

		// copy widget tree
		UWidgetTree* CopiedTree = DuplicateObject<UWidgetTree>(TreeOwner->GetWidgetTreeArchetype(), NewWidgetBP, TEXT("WidgetTree"));
		CopiedTree->ClearFlags(TemplateFlags);
		CopiedTree->SetFlags(RF_Transactional);
		CopiedTree->ForEachWidget([TemplateFlags, &GeneratedNames](UWidget* Widget)
		{
			Widget->ClearFlags(TemplateFlags);
			Widget->SetFlags(RF_Transactional);
			GeneratedNames.Add(Widget->GetFName());
		});
		NewWidgetBP->WidgetTree = CopiedTree;

		// copy widget animations
		NewWidgetBP->Animations.Empty();
		for (UWidgetAnimation* SourceAnim : TreeOwner->Animations)
		{
			if (!SourceAnim)
			{
				continue;
			}
			UWidgetAnimation* CopiedAnim = DuplicateObject<UWidgetAnimation>(SourceAnim, NewWidgetBP, SourceAnim->GetFName());
			CopiedAnim->ClearFlags(TemplateFlags);
			CopiedAnim->SetFlags(RF_Transactional);
			NewWidgetBP->Animations.Add(CopiedAnim);
			GeneratedNames.Add(CopiedAnim->GetFName());
		}

		return GeneratedNames;
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InContext);
		if (SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = SelectedAssets[0];

		UWidgetBlueprintGeneratedClass* WidgetClass = ResolveWidgetClass(AssetData);
		if (!WidgetClass)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotAWidget", "That asset is not a compiled widget blueprint."));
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
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Widget Copy"))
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
		UBlueprint* NewWidgetBP = UE::Meatload::CreateWidgetBlueprintCopy(WidgetClass, Package, NewBPName, Error);
		if (!NewWidgetBP)
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			return;
		}

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewWidgetBP);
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
		Section.AddDynamicEntry("MeatloadMakeUncookedWidgetCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
		{
			const TArray<FAssetData> SelectedAssets = UE::MeatloadCompat::GetSelectedAssets(InSection);
			if (SelectedAssets.Num() != 1 || !IsCompiledWidgetAsset(SelectedAssets[0]))
			{
				return;
			}

			FToolUIAction UIAction;
			UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

			InSection.AddMenuEntry(
				"MakeUncookedWidgetCopy",
				LOCTEXT("MakeUncookedWidgetCopy", "Make Uncooked Widget Copy"),
				LOCTEXT("MakeUncookedWidgetCopyTooltip", "Create a new editable, uncooked UMG widget blueprint with a copy of this widget's tree and animations (same parent class), with its graphs rebuilt from the cooked bytecode."),
				FSlateIcon(MEATLOAD_APP_STYLE_NAME, MEATLOAD_DUPLICATE_ICON),
				UIAction);
		}));
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			RegisterMenuForClass(UWidgetBlueprintGeneratedClass::StaticClass());
			RegisterMenuForClass(UWidgetBlueprint::StaticClass());
		}));
	});
}

UBlueprint* UE::Meatload::CreateWidgetBlueprintCopy(UWidgetBlueprintGeneratedClass* SourceClass, UPackage* Package, FName Name, FText& OutError)
{
	if (!SourceClass || !Package || Name == NAME_None)
	{
		OutError = LOCTEXT("BadArguments", "No source class, package or name given.");
		return nullptr;
	}

	UClass* ParentClass = SourceClass->GetSuperClass();
	if (!ParentClass || !FKismetEditorUtilities::CanCreateBlueprintOfClass(ParentClass))
	{
		OutError = LOCTEXT("BadParent", "Cannot create a widget blueprint from this widget's parent class.");
		return nullptr;
	}

	UWidgetBlueprintGeneratedClass* TreeOwner = CompiledWidgetCopyAction::ResolveTreeOwner(SourceClass);
	UWidgetTree* SourceTree = TreeOwner->GetWidgetTreeArchetype();
	if (!SourceTree || !SourceTree->RootWidget)
	{
		OutError = LOCTEXT("NoTree", "This widget has no widget tree to copy.");
		return nullptr;
	}

	UWidgetBlueprint* NewWidgetBP = Cast<UWidgetBlueprint>(
		FKismetEditorUtilities::CreateBlueprint(
			ParentClass, Package, Name, BPTYPE_Normal,
			UWidgetBlueprint::StaticClass(), UWidgetBlueprintGeneratedClass::StaticClass(),
			TEXT("UMGEditor")));
	if (!NewWidgetBP)
	{
		OutError = LOCTEXT("CreateFailed", "Failed to create the widget blueprint.");
		return nullptr;
	}

	FReconstructOptions Options;
	Options.SkipVariableNames = CompiledWidgetCopyAction::CopyTreeAndAnimations(TreeOwner, NewWidgetBP);
	Options.bReconstructComponentTree = false; // widget blueprints have no SimpleConstructionScript
	ReconstructStructure(SourceClass, NewWidgetBP, Options);
	CompileAndCopyDefaults(SourceClass, NewWidgetBP);

	FAssetRegistryModule::AssetCreated(NewWidgetBP);
	Package->MarkPackageDirty();
	return NewWidgetBP;
}

#undef LOCTEXT_NAMESPACE
