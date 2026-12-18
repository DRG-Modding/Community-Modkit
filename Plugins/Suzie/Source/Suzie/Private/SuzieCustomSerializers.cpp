#include "SuzieCustomSerializers.h"

#include "UObject/Class.h"
#include "UObject/UnrealType.h"
#include "Math/Color.h"

namespace SuzieCustomSerializers
{
    // DRG: the only natively serialized game structs in the jmap (STRUCT_SerializeNative outside engine modules) are mod.io's.
    // Formats from the mod.io UE4 plugin (MIT), ModioCommonTypes.h and, for the UI ones, tag v2023.11 of github.com/modio/modio-ue
    // (Source/ModioUI/.../UI/Styles/ModioUIColorRef.cpp, ModioUIColor.h)

    // FModioModID / FModioGameID / FModioUserID / FModioFileMetadataID: Ar << int64 ID
    static bool SerializeModioInt64ID(FArchive& Ar, void* Data, UScriptStruct* Struct)
    {
        Ar << *static_cast<int64*>(Data);
        return true;
    }

    // FModioUIColorRef: Ar << FName ColorName (its only property, at offset 0). Saves an invalid name as NAME_None
    static bool SerializeModioUIColorRef(FArchive& Ar, void* Data, UScriptStruct* Struct)
    {
        FName& ColorName = *static_cast<FName*>(Data);
        if (Ar.IsSaving() && !ColorName.IsValid())
        {
            FName EmptyName(NAME_None);
            Ar << EmptyName;
        }
        else
        {
            Ar << ColorName;
        }
        return true;
    }

    // FModioUIColor: Ar << FLinearColor. In the game the struct holds the color behind a TSharedPtr (no reflected properties);
    // the editor's dynamic struct is opaque storage of the same size, so the color is kept in its first 16 bytes
    static bool SerializeModioUIColor(FArchive& Ar, void* Data, UScriptStruct* Struct)
    {
        static_assert(sizeof(FLinearColor) == 16, "FModioUIColor storage holds an FLinearColor");
        if (Struct && Struct->GetStructureSize() < static_cast<int32>(sizeof(FLinearColor)))
        {
            return false;
        }
        Ar << *static_cast<FLinearColor*>(Data);
        return true;
    }

    FStructSerializeFn FindStructSerializer(const FString& StructPath)
    {
        static const TMap<FString, FStructSerializeFn> Serializers = {
            { TEXT("/Script/Modio.ModioModID"), &SerializeModioInt64ID },
            { TEXT("/Script/Modio.ModioGameID"), &SerializeModioInt64ID },
            { TEXT("/Script/Modio.ModioUserID"), &SerializeModioInt64ID },
            { TEXT("/Script/Modio.ModioFileMetadataID"), &SerializeModioInt64ID },
            { TEXT("/Script/ModioUI.ModioUIColorRef"), &SerializeModioUIColorRef },
            { TEXT("/Script/ModioUI.ModioUIColor"), &SerializeModioUIColor },
        };
        const FStructSerializeFn* Found = Serializers.Find(StructPath);
        return Found ? *Found : nullptr;
    }
}
