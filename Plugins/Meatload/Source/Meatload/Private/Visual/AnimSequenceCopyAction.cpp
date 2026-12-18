#include "MeatloadCompat.h"
// UE5-only: uses DynamicMesh / animation data model APIs. The UE4 version is still to be written.
#if MEATLOAD_UE5
// Add a new asset action on cooked animation sequences to bake their compressed data into a new, uncooked, editable sequence

#include "Animation/AnimSequence.h"
#include "Animation/AnimationAsset.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/Skeleton.h"
#include "BoneIndices.h"
#include "Curves/RichCurve.h"
#include "EditorFramework/AssetImportData.h"

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "Styling/AppStyle.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Misc/ScopedSlowTask.h"
#include "Modules/ModuleManager.h"
#include "Serialization/ArchiveReplaceObjectRef.h"
#include "UObject/Package.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"

#define LOCTEXT_NAMESPACE "MeatloadAnimSequenceCopy"

namespace CompiledAnimSequenceCopyAction
{
	static bool IsCookedAnimSequenceAsset(const FAssetData& AssetData)
	{
		if (!AssetData.IsValid() || !UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags))
		{
			return false;
		}
		const UClass* AssetClass = AssetData.GetClass();
		return AssetClass && AssetClass->IsChildOf(UAnimSequence::StaticClass());
	}

	// Copies the cooked asset's properties and its instanced subobjects (notifies, metadata, user data) onto the new sequence
	static void CopyPropertiesAndSubobjects(UAnimSequence* Source, UAnimSequence* Target)
	{
		for (TFieldIterator<FProperty> PropIt(Source->GetClass()); PropIt; ++PropIt)
		{
			const FProperty* Property = *PropIt;
			if (Property->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_EditorOnly))
			{
				continue;
			}
			Property->CopyCompleteValue_InContainer(Target, Source);
		}

		TArray<UObject*> Subobjects;
		GetObjectsWithOuter(Source, Subobjects, /*bIncludeNestedObjects=*/false);

		TMap<UObject*, UObject*> ReplacementMap;
		ReplacementMap.Add(Source, Target);
		for (UObject* Subobject : Subobjects)
		{
			if (Subobject->IsA<UAssetImportData>() || Subobject->GetClass()->ImplementsInterface(UAnimationDataModel::StaticClass()))
			{
				continue;
			}
			ReplacementMap.Add(Subobject, DuplicateObject<UObject>(Subobject, Target, Subobject->GetFName()));
		}

		FArchiveReplaceObjectRef<UObject> ReplaceAr(Target, ReplacementMap, EArchiveReplaceObjectFlags::IgnoreOuterRef | EArchiveReplaceObjectFlags::IgnoreArchetypeRef);

		// Notify tracks are editor-only and stripped at cook; recreate one per track index the notifies use
		int32 NumTracks = 1;
		for (const FAnimNotifyEvent& Notify : Target->Notifies)
		{
			NumTracks = FMath::Max(NumTracks, FMath::Clamp(Notify.TrackIndex, 0, 20) + 1);
		}
		Target->AnimNotifyTracks.Reset();
		for (int32 TrackIndex = 0; TrackIndex < NumTracks; ++TrackIndex)
		{
			Target->AnimNotifyTracks.Add(FAnimNotifyTrack(*FString::FromInt(TrackIndex + 1), FLinearColor::White));
		}
		Target->RefreshCacheData();
	}

	// Samples the cooked compressed bone tracks and curves once per key and writes them into the new sequence's data model
	static bool BakeCompressedData(UAnimSequence* Source, UAnimSequence* Target, FText& OutError)
	{
		USkeleton* Skeleton = Source->GetSkeleton();
		const FReferenceSkeleton& RefSkeleton = Skeleton->GetReferenceSkeleton();
		const FFrameRate FrameRate = Source->GetSamplingFrameRate();
		const double PlayLength = static_cast<double>(Source->GetPlayLength());

		TArray<int32> SkeletonBoneIndices;
		TArray<FName> CurveNames;
		int32 NumKeys = 0;
		{
			const UAnimSequence::FScopedCompressedAnimSequence CompressedData = Source->GetCompressedData();
			if (!CompressedData.Get().IsValid(Source))
			{
				OutError = LOCTEXT("NoCompressedData", "This animation has no valid compressed data to bake.");
				return false;
			}
			for (const FTrackToSkeletonMap& TrackMap : CompressedData.Get().CompressedTrackToSkeletonMapTable)
			{
				SkeletonBoneIndices.Add(TrackMap.BoneTreeIndex);
			}
			for (const FAnimCompressedCurveIndexedName& IndexedName : CompressedData.Get().IndexedCurveNames)
			{
				CurveNames.Add(IndexedName.CurveName);
			}
			NumKeys = CompressedData.Get().CompressedDataStructure
				? CompressedData.Get().CompressedDataStructure->CompressedNumberOfKeys
				: FrameRate.AsFrameTime(PlayLength).RoundToFrame().Value + 1;
		}

		const int32 NumFrames = FMath::Max(NumKeys - 1, 1);
		const int32 NumSampledKeys = NumFrames + 1;

		FScopedSlowTask SlowTask(static_cast<float>(SkeletonBoneIndices.Num() + CurveNames.Num()), LOCTEXT("Baking", "Baking cooked animation"));
		SlowTask.MakeDialog();

		IAnimationDataController& Controller = Target->GetController();
		Controller.InitializeModel();
		Controller.OpenBracket(LOCTEXT("BakeBracket", "Bake cooked animation"), /*bShouldTransact=*/false);
		Controller.SetFrameRate(FrameRate, false);
		Controller.SetNumberOfFrames(FFrameNumber(NumFrames), false);

		auto KeyTime = [&](int32 KeyIndex)
		{
			return FMath::Min(FrameRate.AsSeconds(FFrameNumber(FMath::Min(KeyIndex, NumKeys - 1))), PlayLength);
		};

		for (const int32 BoneIndex : SkeletonBoneIndices)
		{
			SlowTask.EnterProgressFrame();
			if (!RefSkeleton.IsValidIndex(BoneIndex))
			{
				continue;
			}

			TArray<FVector3f> PositionKeys;
			TArray<FQuat4f> RotationKeys;
			TArray<FVector3f> ScaleKeys;
			PositionKeys.Reserve(NumSampledKeys);
			RotationKeys.Reserve(NumSampledKeys);
			ScaleKeys.Reserve(NumSampledKeys);

			for (int32 KeyIndex = 0; KeyIndex < NumSampledKeys; ++KeyIndex)
			{
				const FAnimExtractContext Context(KeyTime(KeyIndex));
				FTransform BoneTransform = RefSkeleton.GetRefBonePose()[BoneIndex];
				Source->GetBoneTransform(BoneTransform, FSkeletonPoseBoneIndex(BoneIndex), Context, /*bUseRawData=*/false);
				PositionKeys.Add(FVector3f(BoneTransform.GetTranslation()));
				RotationKeys.Add(FQuat4f(BoneTransform.GetRotation().GetNormalized()));
				ScaleKeys.Add(FVector3f(BoneTransform.GetScale3D()));
			}

			const FName BoneName = RefSkeleton.GetBoneName(BoneIndex);
			Controller.AddBoneCurve(BoneName, false);
			Controller.SetBoneTrackKeys(BoneName, PositionKeys, RotationKeys, ScaleKeys, false);
		}

		for (const FName CurveName : CurveNames)
		{
			SlowTask.EnterProgressFrame();

			TArray<FRichCurveKey> CurveKeys;
			CurveKeys.Reserve(NumSampledKeys);
			for (int32 KeyIndex = 0; KeyIndex < NumSampledKeys; ++KeyIndex)
			{
				const double Time = KeyTime(KeyIndex);
				FRichCurveKey& Key = CurveKeys.Emplace_GetRef(static_cast<float>(Time), Source->EvaluateCurveData(CurveName, FAnimExtractContext(Time)));
				Key.InterpMode = RCIM_Linear;
			}

			const FAnimationCurveIdentifier CurveId(CurveName, ERawCurveTrackTypes::RCT_Float);
			Controller.AddCurve(CurveId, AACF_DefaultCurve, false);
			Controller.SetCurveKeys(CurveId, CurveKeys, false);
		}

		Controller.NotifyPopulated();
		Controller.CloseBracket(false);
		return true;
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(InContext);
		if (!Context || Context->SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = Context->SelectedAssets[0];
		UAnimSequence* Source = Cast<UAnimSequence>(AssetData.GetAsset());
		if (!Source)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotAnAnimSequence", "That asset is not an animation sequence."));
			return;
		}
		if (!Source->GetSkeleton())
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NoSkeleton", "This animation has no skeleton, so its tracks can't be baked."));
			return;
		}
		if (Source->IsValidAdditive())
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("Additive", "Additive animations store deltas against a base pose, so baking them isn't supported yet."));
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
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Animation Copy"))
			.DefaultAssetPath(FText::FromString(UniquePackageName));

		if (PickAssetPathWidget->ShowModal() != EAppReturnType::Ok)
		{
			return;
		}

		const FString UserPackageName = PickAssetPathWidget->GetFullAssetPath().ToString();
		const FName NewAssetName(*FPackageName::GetLongPackageAssetName(UserPackageName));
		if (NewAssetName == NAME_None)
		{
			return;
		}

		UPackage* Package = CreatePackage(*UserPackageName);
		if (!Package)
		{
			return;
		}

		UAnimSequence* NewSequence = NewObject<UAnimSequence>(Package, Source->GetClass(), NewAssetName, RF_Public | RF_Standalone | RF_Transactional);
		CopyPropertiesAndSubobjects(Source, NewSequence);
		NewSequence->SetSkeleton(Source->GetSkeleton());

		FText Error;
		if (!BakeCompressedData(Source, NewSequence, Error))
		{
			FMessageDialog::Open(EAppMsgType::Ok, Error);
			NewSequence->ClearFlags(RF_Public | RF_Standalone);
			NewSequence->MarkAsGarbage();
			return;
		}

		FAssetRegistryModule::AssetCreated(NewSequence);
		Package->MarkPackageDirty();

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewSequence);
		}
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			UToolMenu* Menu = UE::ContentBrowser::ExtendToolMenu_AssetContextMenu(UAnimSequence::StaticClass());
			if (!Menu)
			{
				return;
			}

			FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");
			Section.AddDynamicEntry("MeatloadMakeUncookedAnimSequenceCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(InSection);
				if (!Context || Context->SelectedAssets.Num() != 1 || !IsCookedAnimSequenceAsset(Context->SelectedAssets[0]))
				{
					return;
				}

				FToolUIAction UIAction;
				UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

				InSection.AddMenuEntry(
					"MakeUncookedAnimSequenceCopy",
					LOCTEXT("MakeUncookedAnimSequenceCopy", "Make Uncooked Animation Copy"),
					LOCTEXT("MakeUncookedAnimSequenceCopyTooltip", "Create a new editable, uncooked animation sequence by sampling this cooked one's compressed bone tracks and curves once per key. The result matches what the game plays; precision lost to compression can't be recovered."),
					FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Duplicate"),
					UIAction);
			}));
		}));
	});
}

#undef LOCTEXT_NAMESPACE

#endif // MEATLOAD_UE5
