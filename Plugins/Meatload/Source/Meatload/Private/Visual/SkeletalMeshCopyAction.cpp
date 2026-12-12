#include "MeatloadCompat.h"
// UE5-only: uses DynamicMesh / animation data model APIs. The UE4 version is still to be written.
#if MEATLOAD_UE5
// Add a new asset action on cooked skeletal meshes to rebuild them from render data into a new, uncooked, editable skeletal mesh

#include "Engine/SkeletalMesh.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMeshToMeshDescription.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshLODRenderDataToDynamicMesh.h"

#include "ContentBrowserMenuContexts.h"
#include "ToolMenus.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "IAssetTools.h"
#include "Dialogs/DlgPickAssetPath.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Editor.h"
#include "RenderingThread.h"
#include "Styling/AppStyle.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/MessageDialog.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"

#define LOCTEXT_NAMESPACE "MeatloadSkeletalMeshCopy"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadSkeletalMesh, Log, All);

namespace CookedSkeletalMeshCopyAction
{
	static bool IsCookedSkeletalMeshAsset(const FAssetData& AssetData)
	{
		return AssetData.IsValid()
			&& UE::MeatloadCompat::IsCookedPackageFlags(AssetData.PackageFlags)
			&& AssetData.AssetClassPath == USkeletalMesh::StaticClass()->GetClassPathName();
	}

	// Streams in every LOD the cooked mesh has on disk, so lower LODs have render data to copy
	static void StreamInAllLODs(USkeletalMesh* Mesh)
	{
		Mesh->WaitForPendingInitOrStreaming();
		const FStreamableRenderResourceState State = Mesh->GetStreamableResourceState();
		if (State.bSupportsStreaming && State.NumResidentLODs < State.MaxNumLODs)
		{
			Mesh->StreamIn(State.MaxNumLODs, /*bHighPrio=*/true);
			Mesh->WaitForPendingInitOrStreaming();
		}
	}

	static bool HasCopyableGeometry(const FSkeletalMeshLODRenderData& LODData)
	{
		return LODData.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices() > 0
			&& LODData.StaticVertexBuffers.StaticMeshVertexBuffer.GetAllowCPUAccess()
			&& LODData.MultiSizeIndexContainer.IsIndexBufferValid();
	}

	// Cooked meshes lose ImportedMaterialSlotName (editor-only), which the build uses to match polygon groups to slots
	static TArray<FSkeletalMaterial> MakeMaterialsWithSlotNames(const TArray<FSkeletalMaterial>& SourceMaterials)
	{
		TArray<FSkeletalMaterial> Materials = SourceMaterials;
		for (int32 Index = 0; Index < Materials.Num(); ++Index)
		{
			FSkeletalMaterial& Material = Materials[Index];
			if (Material.MaterialSlotName.IsNone())
			{
				Material.MaterialSlotName = *FString::Printf(TEXT("Slot_%d"), Index);
			}
			if (Material.ImportedMaterialSlotName.IsNone())
			{
				Material.ImportedMaterialSlotName = Material.MaterialSlotName;
			}
		}
		return Materials;
	}

	static void CopyAssetSettings(USkeletalMesh* Source, USkeletalMesh* Target)
	{
		Target->SetSkeleton(Source->GetSkeleton());
		Target->SetRefSkeleton(Source->GetRefSkeleton());
		Target->CalculateInvRefMatrices();
		Target->SetMaterials(MakeMaterialsWithSlotNames(Source->GetMaterials()));
		Target->SetPhysicsAsset(Source->GetPhysicsAsset());
		Target->SetShadowPhysicsAsset(Source->GetShadowPhysicsAsset());
		Target->SetPostProcessAnimBlueprint(Source->GetPostProcessAnimBlueprint());
		Target->SetLODSettings(Source->GetLODSettings());
		Target->SetDefaultAnimatingRig(Source->GetDefaultAnimatingRig());
		Target->SetPositiveBoundsExtension(Source->GetPositiveBoundsExtension());
		Target->SetNegativeBoundsExtension(Source->GetNegativeBoundsExtension());
		Target->NaniteSettings = Source->NaniteSettings;

		for (const USkeletalMeshSocket* Socket : Source->GetMeshOnlySocketList())
		{
			if (Socket)
			{
				Target->AddSocket(DuplicateObject<USkeletalMeshSocket>(Socket, Target), /*bAddToSkeleton=*/false);
			}
		}
	}

	static FSkeletalMeshLODInfo MakeLODInfo(const FSkeletalMeshLODInfo* SourceInfo, int32 NewLODIndex)
	{
		FSkeletalMeshLODInfo Info;
		if (SourceInfo)
		{
			Info.ScreenSize = SourceInfo->ScreenSize;
			Info.LODHysteresis = SourceInfo->LODHysteresis;
			Info.LODMaterialMap = SourceInfo->LODMaterialMap;
			Info.bAllowCPUAccess = SourceInfo->bAllowCPUAccess;
			Info.bSupportUniformlyDistributedSampling = SourceInfo->bSupportUniformlyDistributedSampling;
			Info.SkinCacheUsage = SourceInfo->SkinCacheUsage;
		}

		// The geometry comes from render data, so keep it as is: no reduction, no recomputed normals or tangents
		Info.bHasBeenSimplified = false;
		Info.ReductionSettings.BaseLOD = NewLODIndex;
		Info.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
		Info.ReductionSettings.NumOfVertPercentage = 1.0f;
		Info.ReductionSettings.MaxNumOfTriangles = MAX_int32;
		Info.ReductionSettings.MaxNumOfVerts = MAX_int32;
		Info.BuildSettings.bRecomputeNormals = false;
		Info.BuildSettings.bRecomputeTangents = false;
		return Info;
	}

	static bool CopyLOD(USkeletalMesh* Source, const FSkeletalMeshLODRenderData& LODData, USkeletalMesh* Target, int32 NewLODIndex)
	{
		using namespace UE::Geometry;

		FDynamicMesh3 DynamicMesh;
		FSkeletalMeshLODRenderDataToDynamicMesh::ConversionOptions ConversionOptions;
		if (!FSkeletalMeshLODRenderDataToDynamicMesh::Convert(&LODData, Source->GetRefSkeleton(), ConversionOptions, DynamicMesh))
		{
			return false;
		}

		Target->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel);
		FMeshDescription* MeshDescription = Target->CreateMeshDescription(NewLODIndex);
		if (!MeshDescription)
		{
			return false;
		}

		FSkeletalMeshAttributes Attributes(*MeshDescription);
		Attributes.Register();

		FDynamicMeshToMeshDescription Converter;
		Converter.Convert(&DynamicMesh, *MeshDescription, /*bCopyTangents=*/true);

		// Polygon group N holds the triangles of material index N
		const TArray<FSkeletalMaterial>& Materials = Target->GetMaterials();
		TPolygonGroupAttributesRef<FName> SlotNames = Attributes.GetPolygonGroupMaterialSlotNames();
		for (const FPolygonGroupID GroupID : MeshDescription->PolygonGroups().GetElementIDs())
		{
			if (Materials.IsValidIndex(GroupID.GetValue()))
			{
				SlotNames.Set(GroupID, Materials[GroupID.GetValue()].ImportedMaterialSlotName);
			}
		}

		return Target->CommitMeshDescription(NewLODIndex);
	}

	static void Execute(const FToolMenuContext& InContext)
	{
		const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(InContext);
		if (!Context || Context->SelectedAssets.Num() != 1)
		{
			return;
		}

		const FAssetData& AssetData = Context->SelectedAssets[0];
		USkeletalMesh* Source = Cast<USkeletalMesh>(AssetData.GetAsset());
		if (!Source)
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NotASkeletalMesh", "That asset is not a skeletal mesh."));
			return;
		}

		StreamInAllLODs(Source);
		FlushRenderingCommands();

		const FSkeletalMeshRenderData* RenderData = Source->GetResourceForRendering();
		TArray<int32> SourceLODs;
		if (RenderData)
		{
			for (int32 LODIndex = 0; LODIndex < RenderData->LODRenderData.Num(); ++LODIndex)
			{
				if (HasCopyableGeometry(RenderData->LODRenderData[LODIndex]))
				{
					SourceLODs.Add(LODIndex);
				}
			}
		}
		if (SourceLODs.IsEmpty())
		{
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("NoRenderData", "This skeletal mesh has no loaded render data with CPU-readable geometry to copy."));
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
			.Title(LOCTEXT("MakeUncookedCopyTitle", "Make Uncooked Skeletal Mesh Copy"))
			.DefaultAssetPath(FText::FromString(UniquePackageName));

		if (PickAssetPathWidget->ShowModal() != EAppReturnType::Ok)
		{
			return;
		}

		const FString UserPackageName = PickAssetPathWidget->GetFullAssetPath().ToString();
		const FName NewMeshName(*FPackageName::GetLongPackageAssetName(UserPackageName));
		if (NewMeshName == NAME_None)
		{
			return;
		}

		UPackage* Package = CreatePackage(*UserPackageName);
		if (!Package)
		{
			return;
		}

		USkeletalMesh* NewMesh = NewObject<USkeletalMesh>(Package, NewMeshName, RF_Public | RF_Standalone | RF_Transactional);
		NewMesh->PreEditChange(nullptr);
		CopyAssetSettings(Source, NewMesh);

		int32 NumCopiedLODs = 0;
		for (const int32 SourceLOD : SourceLODs)
		{
			NewMesh->AddLODInfo(MakeLODInfo(Source->GetLODInfo(SourceLOD), NumCopiedLODs));
			if (!CopyLOD(Source, RenderData->LODRenderData[SourceLOD], NewMesh, NumCopiedLODs))
			{
				UE_LOG(LogMeatloadSkeletalMesh, Warning, TEXT("%s: could not copy LOD %d, it and later LODs are skipped"), *Source->GetName(), SourceLOD);
				NewMesh->RemoveLODInfo(NumCopiedLODs);
				break;
			}
			++NumCopiedLODs;
		}

		if (NumCopiedLODs == 0)
		{
			NewMesh->ClearFlags(RF_Public | RF_Standalone);
			NewMesh->MarkAsGarbage();
			FMessageDialog::Open(EAppMsgType::Ok, LOCTEXT("CopyFailed", "Could not rebuild any LOD of this skeletal mesh from its render data."));
			return;
		}

		NewMesh->SetHasVertexColors(Source->GetHasVertexColors());
		NewMesh->SetVertexColorGuid(Source->GetHasVertexColors() ? FGuid::NewGuid() : FGuid());
		NewMesh->PostEditChange();

		FAssetRegistryModule::AssetCreated(NewMesh);
		Package->MarkPackageDirty();

		UE_LOG(LogMeatloadSkeletalMesh, Log, TEXT("%s: copied %d of %d render LODs (first source LOD %d) to %s"),
			*Source->GetName(), NumCopiedLODs, RenderData->LODRenderData.Num(), SourceLODs[0], *NewMesh->GetPathName());

		if (GEditor)
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(NewMesh);
		}
	}

	static FDelayedAutoRegisterHelper DelayedAutoRegister(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateLambda([]()
		{
			FToolMenuOwnerScoped OwnerScoped(UE_MODULE_NAME);
			UToolMenu* Menu = UE::ContentBrowser::ExtendToolMenu_AssetContextMenu(USkeletalMesh::StaticClass());
			if (!Menu)
			{
				return;
			}

			FToolMenuSection& Section = Menu->FindOrAddSection("GetAssetActions");
			Section.AddDynamicEntry("MeatloadMakeUncookedSkeletalMeshCopyDynamic", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& InSection)
			{
				const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(InSection);
				if (!Context || Context->SelectedAssets.Num() != 1 || !IsCookedSkeletalMeshAsset(Context->SelectedAssets[0]))
				{
					return;
				}

				FToolUIAction UIAction;
				UIAction.ExecuteAction = FToolMenuExecuteAction::CreateStatic(&Execute);

				InSection.AddMenuEntry(
					"MakeUncookedSkeletalMeshCopy",
					LOCTEXT("MakeUncookedSkeletalMeshCopy", "Make Uncooked Skeletal Mesh Copy"),
					LOCTEXT("MakeUncookedSkeletalMeshCopyTooltip", "Create a new editable, uncooked skeletal mesh rebuilt from this cooked mesh's render data: geometry, skin weights, UVs, normals, tangents, vertex colors, materials, sockets, skeleton and physics asset. Morph targets and clothing are stripped at cook and are not copied. Vertices split at UV and normal seams stay split."),
					FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Duplicate"),
					UIAction);
			}));
		}));
	});
}

#undef LOCTEXT_NAMESPACE

#endif // MEATLOAD_UE5
