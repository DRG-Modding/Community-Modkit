#pragma once

// Engine version shims so Meatload builds on UE4.27 as well as UE5.
#include "CoreMinimal.h"
#include "Runtime/Launch/Resources/Version.h"
#include "UObject/Script.h"

#define MEATLOAD_UE5 (ENGINE_MAJOR_VERSION >= 5)

#if MEATLOAD_UE5
#include "Styling/AppStyle.h"
#define MEATLOAD_APP_STYLE_NAME FAppStyle::GetAppStyleSetName()
#define MEATLOAD_DUPLICATE_ICON "Icons.Duplicate"
#else
#include "EditorStyleSet.h"
#define MEATLOAD_APP_STYLE_NAME FEditorStyle::GetStyleSetName()
#define MEATLOAD_DUPLICATE_ICON "GenericCommands.Duplicate"

// UE5 renamed EX_PrimitiveCast to EX_Cast
inline constexpr EExprToken EX_Cast = EX_PrimitiveCast;

// Opcodes that only exist in UE5. They get distinct values that UE4 bytecode never contains,
// so switch statements keep compiling and those branches are simply unreachable.
inline constexpr EExprToken EX_NothingInt32 = (EExprToken)0xF0;
inline constexpr EExprToken EX_BitFieldConst = (EExprToken)0xF1;
inline constexpr EExprToken EX_DoubleConst = (EExprToken)0xF2;
inline constexpr EExprToken EX_Vector3fConst = (EExprToken)0xF3;
inline constexpr EExprToken EX_AutoRtfmTransact = (EExprToken)0xF4;
inline constexpr EExprToken EX_AutoRtfmStopTransact = (EExprToken)0xF5;
inline constexpr EExprToken EX_AutoRtfmAbortIfNot = (EExprToken)0xF6;

// Cast sub-codes that only exist in UE5 (large world coordinates)
inline constexpr uint8 CST_DoubleToFloat = 0xF0;
inline constexpr uint8 CST_FloatToDouble = 0xF1;

// The placeholder opcodes above are outside EExprToken's declared values
#ifdef _MSC_VER
#pragma warning(disable : 4063)
#endif

// TArray::RemoveAt/SetNum take a bool in UE4
namespace EAllowShrinking { enum { No = 0, Yes = 1 }; }
#endif

#include "AssetRegistry/AssetData.h"
#include "ToolMenus.h"
#include "ContentBrowserMenuContexts.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphSchema_K2.h"

namespace UE::MeatloadCompat
{
	inline bool IsAssetClass(const FAssetData& AssetData, const UClass* Class)
	{
#if MEATLOAD_UE5
		return AssetData.AssetClassPath == Class->GetClassPathName();
#else
		return AssetData.AssetClass == Class->GetFName();
#endif
	}

	inline FString GetObjectPathString(const FAssetData& AssetData)
	{
#if MEATLOAD_UE5
		return AssetData.GetObjectPathString();
#else
		return AssetData.ObjectPath.ToString();
#endif
	}

	inline UToolMenu* ExtendAssetContextMenu(UClass* Class)
	{
#if MEATLOAD_UE5
		return UE::ContentBrowser::ExtendToolMenu_AssetContextMenu(Class);
#else
		return UToolMenus::Get()->ExtendMenu(*(FString(TEXT("ContentBrowser.AssetContextMenu.")) + Class->GetName()));
#endif
	}

	// Selected assets of a Content Browser asset context menu (UE4 only exposes the loaded objects)
	template <typename ContextOrSection>
	inline TArray<FAssetData> GetSelectedAssets(const ContextOrSection& In)
	{
#if MEATLOAD_UE5
		const UContentBrowserAssetContextMenuContext* Context = UContentBrowserAssetContextMenuContext::FindContextWithAssets(In);
		return Context ? Context->SelectedAssets : TArray<FAssetData>();
#else
		TArray<FAssetData> Assets;
		if (const UContentBrowserAssetContextMenuContext* Context = In.template FindContext<UContentBrowserAssetContextMenuContext>())
		{
			for (const TWeakObjectPtr<UObject>& Object : Context->SelectedObjects)
			{
				if (UObject* Loaded = Object.Get())
				{
					Assets.Emplace(Loaded);
				}
			}
		}
		return Assets;
#endif
	}

	// UE4 pak (non-IoStore) loads leave cooked packages with PKG_FilterEditorOnly but not PKG_Cooked (only the IoStore loader adds it)
	inline bool IsCookedPackageFlags(uint32 PackageFlags)
	{
		return (PackageFlags & (PKG_Cooked | PKG_FilterEditorOnly)) != 0;
	}

	inline UEdGraphPin* GetThenPin(const UEdGraphNode* Node)
	{
		return Node ? Node->FindPin(UEdGraphSchema_K2::PN_Then) : nullptr;
	}
}
