#include "SuziePlugin.h"
#include "Engine/BlueprintCore.h"
#include "SuzieCustomSerializers.h"
#include "Misc/FileHelper.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Engine/Blueprint.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/Package.h"
#include "UObject/ObjectMacros.h"
#include "UObject/UnrealType.h"
#include "UObject/PropertyPortFlags.h"
#include "HAL/PlatformFileManager.h"
#include "Editor/EditorEngine.h"
#include "Framework/Commands/UICommandList.h"
#include "Engine/EngineTypes.h"
#include "PropertyEditorModule.h"
#include "SuzieDecompressionHelper.h"
#include "Widgets/Docking/SDockTab.h"
#include "UObject/UObjectAllocator.h"
#include "UObject/UObjectHash.h"
#include "UObject/SparseDelegate.h"
#if ENGINE_MAJOR_VERSION >= 5
#include "Serialization/AsyncLoadingEvents.h"
#endif
#include "Serialization/ArchiveReplaceObjectRef.h"
#include "Misc/ScopedSlowTask.h"
#include "Engine/NetConnection.h"
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3
#include "UObject/PropertyOptional.h"
#endif

DEFINE_LOG_CATEGORY(LogSuzie);

#define LOCTEXT_NAMESPACE "FSuziePluginModule"

void FSuziePluginModule::StartupModule()
{
    UE_LOG(LogSuzie, Display, TEXT("Suzie plugin starting"));

    ProcessAllJsonClassDefinitions();

#if ENGINE_MAJOR_VERSION >= 5
    // Register our freshly generated /Script/ classes with the IoStore loader's global import store.
    // The loader registered all script objects early in startup (before this PostEngineInit module
    // ran), so cooked game packages reference our classes by a script-import hash the loader cannot
    // yet resolve. Re-running the registration is idempotent and additive.
    // UE4 legacy (pak) loading resolves script imports by path, so it needs nothing here.
    NotifyRegistrationComplete();
#endif
}

void FSuziePluginModule::ShutdownModule()
{
    UE_LOG(LogSuzie, Display, TEXT("Suzie plugin shutting down"));
}

void FSuziePluginModule::ProcessAllJsonClassDefinitions()
{
    
    // Define where we expect JSON class definitions to be
    const FString JsonClassesPath = FPaths::ProjectContentDir() / TEXT("DynamicClasses");
    
    // Check if directory exists
    if (!FPlatformFileManager::Get().GetPlatformFile().DirectoryExists(*JsonClassesPath))
    {
        UE_LOG(LogSuzie, Warning, TEXT("JSON Classes directory not found: %s"), *JsonClassesPath);
        return;
    }
    
    // Find all JSON files and compressed JSON files
    TArray<FString> JsonFileNames;
    IFileManager::Get().FindFiles(JsonFileNames, *JsonClassesPath, TEXT("*.jmap"));

    TArray<FString> CompressedJsonFileNames;
    IFileManager::Get().FindFiles(CompressedJsonFileNames, *JsonClassesPath, TEXT("*.jmap.gz"));
    
    UE_LOG(LogSuzie, Display, TEXT("Found %d JSON class definition files"), JsonFileNames.Num() + CompressedJsonFileNames.Num());

    // This can potentially take some time so show a progress task
    const int32 TotalAmountOfWork = JsonFileNames.Num() + CompressedJsonFileNames.Num();
    FScopedSlowTask GenerateDynamicClassesTask(TotalAmountOfWork, LOCTEXT("GeneratingDynamicClasses", "Suzie: Generating Dynamic Classes"));
    GenerateDynamicClassesTask.Visibility = ESlowTaskVisibility::ForceVisible;
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3    
    GenerateDynamicClassesTask.Visibility = ESlowTaskVisibility::Important;
    GenerateDynamicClassesTask.ForceRefresh();
#endif
    
    // Process each JSON file
    for (const FString& JsonFileName : JsonFileNames)
    {
        GenerateDynamicClassesTask.EnterProgressFrame(1, FText::Format(LOCTEXT("ProcessingJsonFile", "Generating classes for file {0}"), FText::AsCultureInvariant(JsonFileName)));
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3    
        GenerateDynamicClassesTask.ForceRefresh();
#endif
        UE_LOG(LogSuzie, Display, TEXT("Processing JSON class definition: %s"), *JsonFileName);
    
        // Read the JSON file
        FString JsonContent;
        if (!FFileHelper::LoadFileToString(JsonContent, *(JsonClassesPath / JsonFileName)))
        {
            UE_LOG(LogSuzie, Error, TEXT("Failed to read JSON file: %s"), *JsonFileName);
            return;
        }
    
        // Parse the JSON
        TSharedPtr<FJsonObject> JsonObject;
        TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(JsonContent);
        if (!FJsonSerializer::Deserialize(JsonReader, JsonObject) || !JsonObject.IsValid())
        {
            UE_LOG(LogSuzie, Error, TEXT("Failed to parse JSON in file: %s"), *JsonFileName);
            continue;
        }
        CreateDynamicClassesForJsonObject(JsonObject);
    }
    
    // Process each compressed JSON file
    for (const FString& CompressedJsonFileName : CompressedJsonFileNames)
    {
        GenerateDynamicClassesTask.EnterProgressFrame(1, FText::Format(LOCTEXT("ProcessingJsonFile", "Generating classes for file {0}"), FText::AsCultureInvariant(CompressedJsonFileName)));
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3    
        GenerateDynamicClassesTask.ForceRefresh();
#endif
        UE_LOG(LogSuzie, Display, TEXT("Processing compressed JSON class definition: %s"), *CompressedJsonFileName);

        // Read binary file contents
        TArray<uint8> CompressedFileContents;
        if (!FFileHelper::LoadFileToArray(CompressedFileContents, *(JsonClassesPath / CompressedJsonFileName)))
        {
            UE_LOG(LogSuzie, Error, TEXT("Failed to read compressed JSON file: %s"), *CompressedJsonFileName);
            return;
        }

        // Attempt to decompress the file as Gzip archive
        TArray<uint8> DecompressedFileContents;
        if (!FSuzieDecompressionHelper::DecompressMemoryGzip(CompressedFileContents, DecompressedFileContents))
        {
            UE_LOG(LogSuzie, Error, TEXT("Failed to decompress compressed JSON file as valid GZIP: %s"), *CompressedJsonFileName);
            return;
        }

        // Parse the binary stream into the string. UE will attempt to guess the encoding for us
        FString JsonContent;
        FFileHelper::BufferToString(JsonContent, DecompressedFileContents.GetData(), DecompressedFileContents.Num());
        
        // Parse the JSON
        TSharedPtr<FJsonObject> JsonObject;
        TSharedRef<TJsonReader<>> JsonReader = TJsonReaderFactory<>::Create(JsonContent);
        if (!FJsonSerializer::Deserialize(JsonReader, JsonObject) || !JsonObject.IsValid())
        {
            UE_LOG(LogSuzie, Error, TEXT("Failed to parse compressed JSON in file: %s"), *CompressedJsonFileName);
            continue;
        }
        CreateDynamicClassesForJsonObject(JsonObject);
    }
}

void FSuziePluginModule::CreateDynamicClassesForJsonObject(const TSharedPtr<FJsonObject>& RootObject)
{
    const TSharedPtr<FJsonObject>* Objects;
    if (!RootObject->TryGetObjectField(TEXT("objects"), Objects))
    {
        UE_LOG(LogSuzie, Error, TEXT("Missing 'objects' map"));
        return;
    }

    // Create class generation context
    FDynamicClassGenerationContext ClassGenerationContext;
    ClassGenerationContext.GlobalObjectMap = *Objects;

    // Create classes, script structs and global delegate functions
    for (auto It = (*Objects)->Values.CreateConstIterator(); It; ++It)
    {
        FString ObjectPath = *It.Key();
        // Full (--all) dumps also contain game content: BlueprintGeneratedClasses show up as
        // "Class" entries but must be loaded from their cooked packages, not generated as native
        // classes. Only /Script/ objects describe native types.
        if (!ObjectPath.StartsWith(TEXT("/Script/")))
        {
            continue;
        }
        FString Type = It.Value()->AsObject()->GetStringField(TEXT("type"));
        if (Type == TEXT("Class"))
        {
            // Meatloaf bug (commit d8179e8): CDOs of UClass-derived native classes will be labeled with Class type, instead of "Object" type, which will result in a crash
            // down the line due to the CDO being created with the wrong class type
            FString PackageName;
            FString ClassName;
            ParseObjectPath(ObjectPath, PackageName, ClassName);
            if (ClassName.StartsWith(TEXT("Default__")))
            {
                continue;
            }
            UE_LOG(LogSuzie, Verbose, TEXT("Creating class %s"), *ObjectPath);
            FindOrCreateClass(ClassGenerationContext, ObjectPath);
        }
        else if (Type == TEXT("ScriptStruct"))
        {
            UE_LOG(LogSuzie, Verbose, TEXT("Creating struct %s"), *ObjectPath);
            FindOrCreateScriptStruct(ClassGenerationContext, ObjectPath);
        }
        else if (Type == TEXT("Enum"))
        {
            UE_LOG(LogSuzie, Verbose, TEXT("Creating enum %s"), *ObjectPath);
            FindOrCreateEnum(ClassGenerationContext, ObjectPath);
        }
        else if (Type == TEXT("Function"))
        {
            UE_LOG(LogSuzie, VeryVerbose, TEXT("Creating function %s"), *ObjectPath);
            FindOrCreateFunction(ClassGenerationContext, ObjectPath);
        }
    }

    // Construct classes that have been created but have not been constructed yet due to nobody referencing them
    while (ClassGenerationContext.ClassesPendingConstruction.Num() > 0)
    {
        TArray<FString> ClassPathsPendingConstruction;
        ClassGenerationContext.ClassesPendingConstruction.GenerateValueArray(ClassPathsPendingConstruction);
        for (const FString& ClassPath : ClassPathsPendingConstruction)
        {
            FindOrCreateClass(ClassGenerationContext, ClassPath);
        }
    }

    // Finalize all classes that we have created now. This includes assembling reference streams, creating default subobjects and populating them with data
    TArray<UClass*> ClassesPendingFinalization;
    ClassGenerationContext.ClassesPendingFinalization.GenerateKeyArray(ClassesPendingFinalization);
    for (UClass* ClassPendingFinalization : ClassesPendingFinalization)
    {
        FinalizeClass(ClassGenerationContext, ClassPendingFinalization);
    }

}

UPackage* FSuziePluginModule::FindOrCreatePackage(FDynamicClassGenerationContext& Context, const FString& PackageName)
{
    int32 UnusedCharacterIndex;
    checkf(!PackageName.FindChar('.', UnusedCharacterIndex) && !PackageName.FindChar(':', UnusedCharacterIndex),
        TEXT("Invalid package name: %s"), *PackageName);
    
    UPackage* Package = CreatePackage(*PackageName);
    Package->SetPackageFlags(PKG_CompiledIn);
    return Package;
}

UClass* FSuziePluginModule::GetPlaceholderNonNativePropertyOwnerClass()
{
    static UBlueprintGeneratedClass* PlaceholderNonNativeOwnerClass = nullptr;
    if (PlaceholderNonNativeOwnerClass == nullptr)
    {
        PlaceholderNonNativeOwnerClass = NewObject<UBlueprintGeneratedClass>(GetTransientPackage(), TEXT("SuziePlaceholderBlueprintClass"), RF_Public | RF_Transient | RF_MarkAsRootSet);
        PlaceholderNonNativeOwnerClass->SetSuperStruct(UObject::StaticClass());
        PlaceholderNonNativeOwnerClass->ClassFlags = CLASS_Abstract | CLASS_Hidden | CLASS_Transient;

        PlaceholderNonNativeOwnerClass->Bind();
        PlaceholderNonNativeOwnerClass->StaticLink(true);
    }
    return PlaceholderNonNativeOwnerClass;
}

UClass* FSuziePluginModule::FindOrCreateUnregisteredClass(FDynamicClassGenerationContext& Context, const FString& ClassPath)
{
    // Attempt to find an existing class first
    if (UClass* ExistingClass = FindObject<UClass>(nullptr, *ClassPath))
    {
        return ExistingClass;
    }
    // We need to handle this case here because of the possibility of native class having a function that requries a child class as an argument
    if (Context.UnregisteredDynamicClassConstructionStack.Contains(ClassPath))
    {
        UE_LOG(LogSuzie, Warning, TEXT("Attempt to re-entry into unregistered class construction for class %s. Likely cause is a parent class using child class as a function argument"), *ClassPath);
        return nullptr;
    }
    Context.UnregisteredDynamicClassConstructionStack.Add(ClassPath);
    
    const TSharedPtr<FJsonObject> ClassDefinition = Context.GlobalObjectMap->GetObjectField(ClassPath);
    checkf(ClassDefinition.IsValid(), TEXT("Failed to find class object by path %s"), *ClassPath);
    
    const FString ObjectType = ClassDefinition->GetStringField(TEXT("type"));
    checkf(ObjectType == TEXT("Class"), TEXT("FindOrCreateUnregisteredClass expected Class object %s, got object of type %s"), *ClassPath, *ObjectType);

    // Meatloaf bug (commit d8179e8): UClass-derived native classes will produce Null super_struct, which will crash Suzie down the line
    // Attempt to recover by assuming UClass parent in this case for this class
    const FString ParentClassPath = ClassDefinition->GetStringField(TEXT("super_struct"));
    // Only create the parent class here, it is constructed in FindOrCreateClass
    UClass* ParentClass = ParentClassPath.IsEmpty() ? UClass::StaticClass() : FindOrCreateUnregisteredClass(Context, ParentClassPath);
    if (!ParentClass)
    {
        UE_LOG(LogSuzie, Warning, TEXT("Parent class not found: %s"), *ParentClassPath);
        return nullptr;
    }
    
    FString PackageName;
    FString ClassName;
    ParseObjectPath(ClassPath, PackageName, ClassName);

    // DeferredRegister for UClass will automatically find the package by name, but we should still prime it before that
    FindOrCreatePackage(Context, PackageName);

    // Note that only flags that are set manually (e.g. non-computed flags) should be listed here
    static const TArray<TPair<FString, EClassFlags>> ClassFlagNameLookup = {
        MakeTuple(FString(TEXT("CLASS_Abstract")), CLASS_Abstract),
        MakeTuple(FString(TEXT("CLASS_EditInlineNew")), CLASS_EditInlineNew),
        MakeTuple(FString(TEXT("CLASS_NotPlaceable")), CLASS_NotPlaceable),
        MakeTuple(FString(TEXT("CLASS_CollapseCategories")), CLASS_CollapseCategories),
        MakeTuple(FString(TEXT("CLASS_Const")), CLASS_Const),
        MakeTuple(FString(TEXT("CLASS_DefaultToInstanced")), CLASS_DefaultToInstanced),
        MakeTuple(FString(TEXT("CLASS_Interface")), CLASS_Interface),
    };

    // Convert class flag names to the class flags bitmask
    EClassFlags ClassFlags = CLASS_Native | CLASS_Intrinsic;
    const TSet<FString> ClassFlagNames = ParseFlags(ClassDefinition->GetStringField(TEXT("class_flags")));
    for (const auto& [ClassFlagName, ClassFlagBit] : ClassFlagNameLookup)
    {
        if (ClassFlagNames.Contains(ClassFlagName))
        {
            ClassFlags |= ClassFlagBit;
        }
    }
    
#if ENGINE_MAJOR_VERSION >= 5
    // UE does not provide a copy constructor for that type, but it is a very much memcpy-able POD type
    FUObjectCppClassStaticFunctions ClassStaticFunctions;
    memcpy(&ClassStaticFunctions, &ParentClass->CppClassStaticFunctions, sizeof(ClassStaticFunctions));
#endif
    
    //Code below is taken from GetPrivateStaticClassBody
    //Allocate memory from ObjectAllocator for class object and call class constructor directly
    UClass* ConstructedClassObject = static_cast<UClass*>(GUObjectAllocator.AllocateUObject(sizeof(UClass), alignof(UClass), true));
    ::new (ConstructedClassObject)UClass(
        EC_StaticConstructor,
        *ClassName,
        ParentClass->GetStructureSize(),
        ParentClass->GetMinAlignment(),
        ClassFlags,
        CASTCLASS_None,
        UObject::StaticConfigName(),
        RF_Public | RF_MarkAsNative | RF_MarkAsRootSet,
        &FSuziePluginModule::PolymorphicClassConstructorInvocationHelper,
        ParentClass->ClassVTableHelperCtorCaller,
#if ENGINE_MAJOR_VERSION >= 5
        MoveTemp(ClassStaticFunctions));
#else
        // UE4 passes the native AddReferencedObjects directly instead of the static functions block
        ParentClass->ClassAddReferencedObjects);
#endif

    //Set super structure and ClassWithin (they are required prior to registering)
    ConstructedClassObject->SetSuperStruct(ParentClass);
    ConstructedClassObject->ClassWithin = UObject::StaticClass();
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
    // Added in 5.5, needs to be carried over from the parent class
    ConstructedClassObject->TotalFieldCount = ParentClass->TotalFieldCount;
#endif

    //Field with cpp type info only exists in editor, in shipping SetCppTypeInfoStatic is empty
    static const FCppClassTypeInfoStatic TypeInfoStatic{false};
    ConstructedClassObject->SetCppTypeInfoStatic(&TypeInfoStatic);
    
    //Register pending object, apply class flags, set static type info and link it
    ConstructedClassObject->RegisterDependencies();
    ConstructedClassObject->DeferredRegister(UClass::StaticClass(), *PackageName, *ClassName);

    Context.ClassesPendingConstruction.Add(ConstructedClassObject, ClassPath);
    Context.UnregisteredDynamicClassConstructionStack.Remove(ClassPath);
    
    UE_LOG(LogSuzie, Verbose, TEXT("Created dynamic class: %s"), *ClassPath);
    return ConstructedClassObject;
}

// Accessor to allow calling SetOffset_Internal on property objects
class FPropertyAccessor : public FProperty
{
public:
    FPropertyAccessor() = delete;
    static void SetPropertyOffsetDirect(FProperty* InProperty, const int32 NewOffset)
    {
        static_cast<FPropertyAccessor*>(InProperty)->SetOffset_Internal(NewOffset);
    }
};

// Internal property type injected into DestructorLink of dynamic classes to force the destruction of their properties (despite the class being marked as native)
class FDynamicClassDestructorCallProperty : public FProperty
{
    TArray<const FProperty*> PropertiesToDestroy;
public:
    explicit FDynamicClassDestructorCallProperty(UClass* InOwner, const TArray<const FProperty*>& InPropertiesToDestroy) :
        FProperty(InOwner, TEXT("DynamicClassDestructorCall"), RF_Public),
        PropertiesToDestroy(InPropertiesToDestroy)
    {
        PropertyFlags |= CPF_ZeroConstructor;
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
        // 5.5 Deprecated direct access to ElementSize, so use SetElementSize instead
        SetElementSize(0);
#else
        // Access ElementSize directly for versions below 5.5
        ElementSize = 0;
#endif
    }
    virtual void LinkInternal(FArchive& Ar) override {}

#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
    // 5.5 Changed logic in UObject::DestroyNonNativeProperties to call FinishDestroy_InContainer instead of DestroyValue_InContainer for Native/Intrinsic classes
    // So for versions above 5.5 we need to override FinishDestroy and ContainsClearOnFinishDestroy rather than DestroyValueInternal
    virtual void DestroyValueInternal(void* Dest) const override {}
    virtual bool ContainsClearOnFinishDestroyInternal(TArray<const FStructProperty*>& EncounteredStructProps) const override { return true; }
    virtual void FinishDestroyInternal(void* Data) const override
    {
        checkf(GetOffset_ForInternal() == 0, TEXT("Dynamic class destructor call property expected to be at offset 0 in the class"));
        for (const FProperty* Property : PropertiesToDestroy)
        {
            Property->DestroyValue_InContainer(Data);
        }
    }
#else
    // For versions below 5.5 UObject::DestroyNonNativeProperties unconditionally calls DestroyValue_InContainer for all properties in destructor link,
    // so we can just override DestroyValue to hook into the destruction logic of the class
    virtual void DestroyValueInternal(void* Dest) const override
    {
        checkf(GetOffset_ForInternal() == 0, TEXT("Dynamic class destructor call property expected to be at offset 0 in the class"));
        for (const FProperty* Property : PropertiesToDestroy)
        {
            Property->DestroyValue_InContainer(Dest);
        }
    }
#endif
};

#if ENGINE_MAJOR_VERSION > 5 || (ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 7)
// UE 5.7 replaced ICppStructOps' virtual functions with a "fake vtable" (FakeVPtr -> FStructOpsFakeVTable):
// a capabilities block followed by plain function pointers that receive no 'this'. The engine only builds
// these from compile-time templates, so for runtime-created structs we keep a fixed pool of slots. Each slot
// owns its own fake vtable (with that struct's capabilities) and a set of template thunks that forward to the
// slot's state object.
namespace SuzieDynamicStructOps
{
    using namespace UE::CoreUObject::Private;

    struct FState
    {
        UScriptStruct::ICppStructOps* ParentCppStructOps = nullptr;
        UScriptStruct* DynamicStruct = nullptr;
        int32 Size = 0;
        int32 ParentInitializedSize = 0;
        bool bHasDestructor = false;
        SuzieCustomSerializers::FStructSerializeFn CustomSerializeFn = nullptr;

        void Construct(void* Dest)
        {
            // Zero the entire buffer to ensure deterministic initialization regardless of prior memory content
            FMemory::Memzero(Dest, Size);

            // Call parent's constructor to initialize the vtable pointer
            if (ParentCppStructOps && !ParentCppStructOps->HasZeroConstructor())
            {
                ParentCppStructOps->Construct(Dest);
            }

            // Initialize child properties that need non-zero construction
            if (DynamicStruct)
            {
                for (FProperty* Property = DynamicStruct->PropertyLink; Property; Property = Property->PropertyLinkNext)
                {
                    if (!Property->IsInContainer(ParentInitializedSize) && !Property->HasAnyPropertyFlags(CPF_ZeroConstructor))
                    {
                        Property->InitializeValue_InContainer(Dest);
                    }
                }
            }
        }

        void Destruct(void* Dest)
        {
            // Destroy child properties that need destruction
            if (DynamicStruct)
            {
                for (FProperty* P = DynamicStruct->DestructorLink; P; P = P->DestructorLinkNext)
                {
                    if (!P->IsInContainer(ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                    {
                        P->DestroyValue_InContainer(Dest);
                    }
                }
            }
            // Call parent's destructor for C++ cleanup (vtable, etc.)
            if (ParentCppStructOps && ParentCppStructOps->HasDestructor())
            {
                ParentCppStructOps->Destruct(Dest);
            }
        }

        // Route through the hand-written binary serializer when one is registered for this struct.
        // Only the FArchive form is provided (HasStructuredSerializer stays false), so SerializeItem
        // adapts structured archives to an FArchive for us. Returning false falls back to default.
        bool Serialize(FArchive& Ar, void* Data)
        {
            return CustomSerializeFn ? CustomSerializeFn(Ar, Data, DynamicStruct) : false;
        }
    };

    static constexpr int32 MaxSlots = 2048;

    // Function pointers must follow the flag bit order: Construct, [ConstructForTests], Destruct, SerializeArchive
    static constexpr EStructOpsFakeVTableFlags VTableFlags =
        EStructOpsFakeVTableFlags::Construct
#if !(UE_BUILD_TEST || UE_BUILD_SHIPPING)
        | EStructOpsFakeVTableFlags::ConstructForTests
#endif
        | EStructOpsFakeVTableFlags::Destruct
        | EStructOpsFakeVTableFlags::SerializeArchive;

    struct alignas(void*) FSlotVTable
    {
        FStructOpsFakeVTable Header;
        void (*Functions[4])();
    };
    static_assert(offsetof(FSlotVTable, Functions) == sizeof(FStructOpsFakeVTable), "function pointers must directly follow the fake vtable header");

    static FState GStates[MaxSlots];
    static FSlotVTable GVTables[MaxSlots];
    static int32 GNumSlots = 0;
    static FCriticalSection GSlotLock;

    template <int32 N> static void ConstructThunk(void* Dest) { GStates[N].Construct(Dest); }
    template <int32 N> static void DestructThunk(void* Dest) { GStates[N].Destruct(Dest); }
    template <int32 N> static bool SerializeThunk(FArchive& Ar, void* Data, UStruct* DefaultsStruct, const void* Defaults) { return GStates[N].Serialize(Ar, Data); }

    struct FThunks
    {
        void (*Construct)(void*);
        void (*Destruct)(void*);
        bool (*Serialize)(FArchive&, void*, UStruct*, const void*);
    };

    template <int32... Ns>
    static const FThunks* MakeThunkTable(TIntegerSequence<int32, Ns...>)
    {
        static const FThunks Table[] = { { &ConstructThunk<Ns>, &DestructThunk<Ns>, &SerializeThunk<Ns> }... };
        return Table;
    }

    static const FThunks* GetThunks()
    {
        static const FThunks* Table = MakeThunkTable(TMakeIntegerSequence<int32, MaxSlots>());
        return Table;
    }

#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 4191) // unsafe conversion between function pointer types
#endif
    // Returns the fake vtable for a newly allocated slot, or nullptr when the pool is exhausted
    static const FStructOpsFakeVTable* AllocateVTable(const FState& InState)
    {
        FScopeLock Lock(&GSlotLock);
        if (GNumSlots >= MaxSlots)
        {
            return nullptr;
        }
        const int32 Slot = GNumSlots++;
        GStates[Slot] = InState;

        FSlotVTable& VTable = GVTables[Slot];
        VTable.Header.Flags = VTableFlags;
        FMemory::Memzero(&VTable.Header.Capabilities, sizeof(VTable.Header.Capabilities));
        VTable.Header.Capabilities.HasZeroConstructor = false;
        VTable.Header.Capabilities.HasDestructor = InState.bHasDestructor;
        VTable.Header.Capabilities.IsPlainOldData = false;
        VTable.Header.Capabilities.HasNoopConstructor = false;
        VTable.Header.Capabilities.HasSerializer = (InState.CustomSerializeFn != nullptr);

        const FThunks& Thunks = GetThunks()[Slot];
        int32 Index = 0;
        VTable.Functions[Index++] = (void(*)())Thunks.Construct;
#if !(UE_BUILD_TEST || UE_BUILD_SHIPPING)
        VTable.Functions[Index++] = (void(*)())Thunks.Construct;
#endif
        VTable.Functions[Index++] = (void(*)())Thunks.Destruct;
        VTable.Functions[Index++] = (void(*)())Thunks.Serialize;
        return &VTable.Header;
    }
#ifdef _MSC_VER
    #pragma warning(pop)
#endif
}

// Synthetic CppStructOps for dynamic structs that inherit from native structs with CppStructOps (e.g. FTableRowBase).
// Ensures proper vtable initialization when struct memory is allocated, preventing crashes on virtual function calls.
// Without this, structs like DataTable row types that inherit from FTableRowBase would have a null vtable pointer,
// causing crashes when the engine calls virtual methods like OnDataTableChanged().
class FDynamicStructCppStructOps : public UScriptStruct::ICppStructOps
{
public:
    // Returns nullptr when the slot pool is exhausted; the struct then falls back to having no CppStructOps
    static FDynamicStructCppStructOps* Create(int32 InSize, int32 InAlignment, UScriptStruct::ICppStructOps* InParentOps, UScriptStruct* InStruct, SuzieCustomSerializers::FStructSerializeFn InSerializeFn = nullptr)
    {
        SuzieDynamicStructOps::FState State;
        State.ParentCppStructOps = InParentOps;
        State.DynamicStruct = InStruct;
        State.Size = InSize;
        State.ParentInitializedSize = InParentOps ? InParentOps->GetSize() : 0;
        State.CustomSerializeFn = InSerializeFn;

        // Destructor is needed if the parent needs destruction or if any child properties need destruction
        State.bHasDestructor = InParentOps && InParentOps->HasDestructor();
        if (!State.bHasDestructor && InStruct)
        {
            for (FProperty* P = InStruct->DestructorLink; P; P = P->DestructorLinkNext)
            {
                if (!P->IsInContainer(State.ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                {
                    State.bHasDestructor = true;
                    break;
                }
            }
        }

        const UE::CoreUObject::Private::FStructOpsFakeVTable* VTable = SuzieDynamicStructOps::AllocateVTable(State);
        if (!VTable)
        {
            UE_LOG(LogSuzie, Error, TEXT("Out of synthetic CppStructOps slots (%d); struct '%s' will have no CppStructOps"),
                SuzieDynamicStructOps::MaxSlots, InStruct ? *InStruct->GetPathName() : TEXT("<null>"));
            return nullptr;
        }
        return new FDynamicStructCppStructOps(InSize, InAlignment, VTable);
    }

private:
    FDynamicStructCppStructOps(int32 InSize, int32 InAlignment, const UE::CoreUObject::Private::FStructOpsFakeVTable* InVTable)
        : ICppStructOps(InSize, InAlignment)
    {
        FakeVPtr = InVTable;
    }
};
#elif ENGINE_MAJOR_VERSION == 4
// UE4 ICppStructOps: every capability is its own pure virtual query, there is no FCapabilities block.
class FDynamicStructCppStructOps : public UScriptStruct::ICppStructOps
{
    UScriptStruct::ICppStructOps* ParentCppStructOps;
    UScriptStruct* DynamicStruct;
    int32 ParentInitializedSize;
    bool bHasDestructor;
    SuzieCustomSerializers::FStructSerializeFn CustomSerializeFn;

public:
    FDynamicStructCppStructOps(int32 InSize, int32 InAlignment, UScriptStruct::ICppStructOps* InParentOps, UScriptStruct* InStruct, SuzieCustomSerializers::FStructSerializeFn InSerializeFn = nullptr)
        : ICppStructOps(InSize, InAlignment)
        , ParentCppStructOps(InParentOps)
        , DynamicStruct(InStruct)
        , ParentInitializedSize(InParentOps ? InParentOps->GetSize() : 0)
        , bHasDestructor(InParentOps && InParentOps->HasDestructor())
        , CustomSerializeFn(InSerializeFn)
    {
        if (!bHasDestructor && InStruct)
        {
            for (FProperty* P = InStruct->DestructorLink; P; P = P->DestructorLinkNext)
            {
                if (!P->IsInContainer(ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                {
                    bHasDestructor = true;
                    break;
                }
            }
        }
    }

    virtual bool HasNoopConstructor() override { return false; }
    virtual bool HasZeroConstructor() override { return false; }
    virtual void Construct(void* Dest) override
    {
        FMemory::Memzero(Dest, GetSize());
        if (ParentCppStructOps && !ParentCppStructOps->HasZeroConstructor())
        {
            ParentCppStructOps->Construct(Dest);
        }
        if (DynamicStruct)
        {
            for (FProperty* Property = DynamicStruct->PropertyLink; Property; Property = Property->PropertyLinkNext)
            {
                if (!Property->IsInContainer(ParentInitializedSize) && !Property->HasAnyPropertyFlags(CPF_ZeroConstructor))
                {
                    Property->InitializeValue_InContainer(Dest);
                }
            }
        }
    }
    virtual void ConstructForTests(void* Dest) override { Construct(Dest); }
    virtual bool HasDestructor() override { return bHasDestructor; }
    virtual void Destruct(void* Dest) override
    {
        if (DynamicStruct)
        {
            for (FProperty* P = DynamicStruct->DestructorLink; P; P = P->DestructorLinkNext)
            {
                if (!P->IsInContainer(ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                {
                    P->DestroyValue_InContainer(Dest);
                }
            }
        }
        if (ParentCppStructOps && ParentCppStructOps->HasDestructor())
        {
            ParentCppStructOps->Destruct(Dest);
        }
    }
    virtual bool HasSerializer() override { return CustomSerializeFn != nullptr; }
    virtual bool HasStructuredSerializer() override { return false; }
    virtual bool Serialize(FArchive& Ar, void* Data) override { return CustomSerializeFn ? CustomSerializeFn(Ar, Data, DynamicStruct) : false; }
    virtual bool Serialize(FStructuredArchive::FSlot Slot, void* Data) override { return false; }
    virtual bool HasPostSerialize() override { return false; }
    virtual void PostSerialize(const FArchive& Ar, void* Data) override {}
    virtual bool HasNetSerializer() override { return false; }
    virtual bool HasNetSharedSerialization() override { return false; }
    virtual bool NetSerialize(FArchive& Ar, class UPackageMap* Map, bool& bOutSuccess, void* Data) override { return false; }
    virtual bool HasNetDeltaSerializer() override { return false; }
    virtual bool NetDeltaSerialize(FNetDeltaSerializeInfo& DeltaParms, void* Data) override { return false; }
    virtual bool HasPostScriptConstruct() override { return false; }
    virtual void PostScriptConstruct(void* Data) override {}
    virtual bool IsPlainOldData() override { return false; }
    virtual bool HasCopy() override { return false; }
    virtual bool Copy(void* Dest, void const* Src, int32 ArrayDim) override { return false; }
    virtual bool HasIdentical() override { return false; }
    virtual bool Identical(const void* A, const void* B, uint32 PortFlags, bool& bOutResult) override { return false; }
    virtual bool HasExportTextItem() override { return false; }
    virtual bool ExportTextItem(FString& ValueStr, const void* PropertyValue, const void* DefaultValue, class UObject* Parent, int32 PortFlags, class UObject* ExportRootScope) override { return false; }
    virtual bool HasImportTextItem() override { return false; }
    virtual bool ImportTextItem(const TCHAR*& Buffer, void* Data, int32 PortFlags, class UObject* OwnerObject, FOutputDevice* ErrorText) override { return false; }
    virtual bool HasAddStructReferencedObjects() override { return false; }
    virtual TPointerToAddStructReferencedObjects AddStructReferencedObjects() override { return nullptr; }
    virtual bool HasSerializeFromMismatchedTag() override { return false; }
    virtual bool HasStructuredSerializeFromMismatchedTag() override { return false; }
    virtual bool SerializeFromMismatchedTag(struct FPropertyTag const& Tag, FArchive& Ar, void* Data) override { return false; }
    virtual bool StructuredSerializeFromMismatchedTag(struct FPropertyTag const& Tag, FStructuredArchive::FSlot Slot, void* Data) override { return false; }
    virtual bool HasGetTypeHash() override { return false; }
    virtual uint32 GetStructTypeHash(const void* Src) override { return 0; }
    virtual EPropertyFlags GetComputedPropertyFlags() const override { return CPF_None; }
    virtual bool IsAbstract() const override { return false; }
};
#else
// Synthetic CppStructOps for dynamic structs that inherit from native structs with CppStructOps (e.g. FTableRowBase).
// Ensures proper vtable initialization when struct memory is allocated, preventing crashes on virtual function calls.
// Without this, structs like DataTable row types that inherit from FTableRowBase would have a null vtable pointer,
// causing crashes when the engine calls virtual methods like OnDataTableChanged().
class FDynamicStructCppStructOps : public UScriptStruct::ICppStructOps
{
    UScriptStruct::ICppStructOps* ParentCppStructOps;
    UScriptStruct* DynamicStruct;
    int32 ParentInitializedSize;
    bool bHasDestructor;
    // Optional hand-written binary serializer for game structs serialized natively in the cooked data
    // (STRUCT_SerializeNative). When set, GetCapabilities reports HasSerializer so PrepareCppStructOps
    // flags the struct STRUCT_SerializeNative and SerializeItem routes through this instead of the
    // tagged/unversioned property path. See SuzieCustomSerializers.
    SuzieCustomSerializers::FStructSerializeFn CustomSerializeFn;

public:
    FDynamicStructCppStructOps(int32 InSize, int32 InAlignment, UScriptStruct::ICppStructOps* InParentOps, UScriptStruct* InStruct, SuzieCustomSerializers::FStructSerializeFn InSerializeFn = nullptr)
        : ICppStructOps(InSize, InAlignment)
        , ParentCppStructOps(InParentOps)
        , DynamicStruct(InStruct)
        , ParentInitializedSize(InParentOps ? InParentOps->GetSize() : 0)
        , bHasDestructor(false)
        , CustomSerializeFn(InSerializeFn)
    {
        // Destructor is needed if the parent needs destruction or if any child properties need destruction
        if (InParentOps && InParentOps->HasDestructor())
        {
            bHasDestructor = true;
        }
        if (!bHasDestructor && InStruct)
        {
            for (FProperty* P = InStruct->DestructorLink; P; P = P->DestructorLinkNext)
            {
                if (!P->IsInContainer(ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                {
                    bHasDestructor = true;
                    break;
                }
            }
        }
    }

    virtual FCapabilities GetCapabilities() const override
    {
        FCapabilities Caps = {};
        Caps.HasZeroConstructor = false;
        Caps.HasDestructor = bHasDestructor;
        Caps.IsPlainOldData = false;
        Caps.HasNoopConstructor = false;
        Caps.HasSerializer = (CustomSerializeFn != nullptr);
        return Caps;
    }

    virtual void Construct(void* Dest) override
    {
        // Zero the entire buffer to ensure deterministic initialization regardless of prior memory content
        FMemory::Memzero(Dest, GetSize());

        // Call parent's constructor to initialize the vtable pointer
        if (ParentCppStructOps && !ParentCppStructOps->HasZeroConstructor())
        {
            ParentCppStructOps->Construct(Dest);
        }

        // Initialize child properties that need non-zero construction
        if (DynamicStruct)
        {
            for (FProperty* Property = DynamicStruct->PropertyLink; Property; Property = Property->PropertyLinkNext)
            {
                if (!Property->IsInContainer(ParentInitializedSize) && !Property->HasAnyPropertyFlags(CPF_ZeroConstructor))
                {
                    Property->InitializeValue_InContainer(Dest);
                }
            }
        }
    }

    virtual void ConstructForTests(void* Dest) override
    {
        Construct(Dest);
    }

    virtual void Destruct(void* Dest) override
    {
        // Destroy child properties that need destruction
        if (DynamicStruct)
        {
            for (FProperty* P = DynamicStruct->DestructorLink; P; P = P->DestructorLinkNext)
            {
                if (!P->IsInContainer(ParentInitializedSize) && !P->HasAnyPropertyFlags(CPF_NoDestructor))
                {
                    P->DestroyValue_InContainer(Dest);
                }
            }
        }
        // Call parent's destructor for C++ cleanup (vtable, etc.)
        if (ParentCppStructOps && ParentCppStructOps->HasDestructor())
        {
            ParentCppStructOps->Destruct(Dest);
        }
    }

    // Route through the hand-written binary serializer when one is registered for this struct.
    // We only implement the FArchive form (HasStructuredSerializer stays false), so SerializeItem
    // adapts structured archives to an FArchive for us. Returning false falls back to default.
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 6
    virtual bool Serialize(FArchive& Ar, void* Data, UStruct* DefaultsStruct, const void* Defaults) override
    {
        return CustomSerializeFn ? CustomSerializeFn(Ar, Data, DynamicStruct) : false;
    }
    virtual bool Serialize(FStructuredArchive::FSlot Slot, void* Data, UStruct* DefaultsStruct, const void* Defaults) override { return false; }
#else
    virtual bool Serialize(FArchive& Ar, void* Data) override
    {
        return CustomSerializeFn ? CustomSerializeFn(Ar, Data, DynamicStruct) : false;
    }
    virtual bool Serialize(FStructuredArchive::FSlot Slot, void* Data) override { return false; }
#endif
    virtual void PostSerialize(const FArchive& Ar, void* Data) override {}
    virtual bool NetSerialize(FArchive& Ar, class UPackageMap* Map, bool& bOutSuccess, void* Data) override { return false; }
    virtual bool NetDeltaSerialize(FNetDeltaSerializeInfo& DeltaParms, void* Data) override { return false; }
    virtual void PostScriptConstruct(void* Data) override {}
    virtual void GetPreloadDependencies(void* Data, TArray<UObject*>& OutDeps) override {}
    virtual bool Copy(void* Dest, void const* Src, int32 ArrayDim) override { return false; }
    virtual bool Identical(const void* A, const void* B, uint32 PortFlags, bool& bOutResult) override { return false; }
    virtual bool ExportTextItem(FString& ValueStr, const void* PropertyValue, const void* DefaultValue, class UObject* Parent, int32 PortFlags, class UObject* ExportRootScope) override { return false; }
    virtual bool ImportTextItem(const TCHAR*& Buffer, void* Data, int32 PortFlags, class UObject* OwnerObject, FOutputDevice* ErrorText) override { return false; }
    virtual bool FindInnerPropertyInstance(FName PropertyName, const void* Data, const FProperty*& OutProp, const void*& OutData) const override { return false; }
    virtual TPointerToAddStructReferencedObjects AddStructReferencedObjects() override { return nullptr; }
    virtual bool SerializeFromMismatchedTag(struct FPropertyTag const& Tag, FArchive& Ar, void* Data) override { return false; }
    virtual bool StructuredSerializeFromMismatchedTag(struct FPropertyTag const& Tag, FStructuredArchive::FSlot Slot, void* Data) override { return false; }
    virtual uint32 GetStructTypeHash(const void* Src) override { return 0; }
    virtual void InitializeIntrusiveUnsetOptionalValue(void* Data) const override {}
    virtual bool IsIntrusiveOptionalValueSet(const void* Data) const override { return false; }
    virtual void ClearIntrusiveOptionalValue(void* Data) const override {}
    virtual bool IsIntrusiveOptionalSafeForGC() const override { return false; }
#if WITH_EDITOR
    virtual bool CanEditChange(const FEditPropertyChain& PropertyChain, const void* Data) const override { return true; }
#endif
    virtual EPropertyVisitorControlFlow Visit(FPropertyVisitorContext& Context, const TFunctionRef<EPropertyVisitorControlFlow(const FPropertyVisitorContext& Context)> InFunc) const override { return EPropertyVisitorControlFlow::StepOver; }
    virtual void* ResolveVisitedPathInfo(void* Data, const FPropertyVisitorInfo& Info) const override { return nullptr; }
};

#endif

// Helper: walks the super struct chain to find the nearest ancestor with CppStructOps
static UScriptStruct::ICppStructOps* FindNearestAncestorCppStructOps(UScriptStruct* Struct)
{
    UScriptStruct* Current = Cast<UScriptStruct>(Struct->GetSuperStruct());
    while (Current)
    {
        UScriptStruct::ICppStructOps* Ops = Current->GetCppStructOps();
        if (Ops)
        {
            return Ops;
        }
        Current = Cast<UScriptStruct>(Current->GetSuperStruct());
    }
    return nullptr;
}

// Helper: checks if a property type can be represented as a blueprint pin.
// Based on UEdGraphSchema_K2::GetPropertyCategoryInfo logic from the engine.
// Container types are unwrapped and their inner/key/value types are checked recursively.
static bool IsPropertyTypeBlueprintSupported(const FProperty* Property)
{
    // Unwrap container types and check inner properties
    if (const FArrayProperty* ArrayProp = CastField<FArrayProperty>(Property))
    {
        return ArrayProp->Inner && IsPropertyTypeBlueprintSupported(ArrayProp->Inner);
    }
    if (const FSetProperty* SetProp = CastField<FSetProperty>(Property))
    {
        return SetProp->ElementProp && IsPropertyTypeBlueprintSupported(SetProp->ElementProp);
    }
    if (const FMapProperty* MapProp = CastField<FMapProperty>(Property))
    {
        // Weak object properties are not supported as map values
        if (MapProp->ValueProp && CastField<FWeakObjectProperty>(MapProp->ValueProp))
        {
            return false;
        }
        return MapProp->KeyProp && IsPropertyTypeBlueprintSupported(MapProp->KeyProp)
            && MapProp->ValueProp && IsPropertyTypeBlueprintSupported(MapProp->ValueProp);
    }
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3
    if (const FOptionalProperty* OptionalProp = CastField<FOptionalProperty>(Property))
    {
        return OptionalProp->GetValueProperty() && IsPropertyTypeBlueprintSupported(OptionalProp->GetValueProperty());
    }
#endif

    // Primitive and common types that always map to blueprint pin categories
    if (Property->IsA<FBoolProperty>()) return true;
    if (Property->IsA<FIntProperty>()) return true;
    if (Property->IsA<FInt64Property>()) return true;
    if (Property->IsA<FFloatProperty>()) return true;
    if (Property->IsA<FDoubleProperty>()) return true;
    if (Property->IsA<FByteProperty>()) return true;
    if (Property->IsA<FNameProperty>()) return true;
    if (Property->IsA<FStrProperty>()) return true;
    if (Property->IsA<FTextProperty>()) return true;

    // Enum types
    if (Property->IsA<FEnumProperty>()) return true;

    // Object types (check derived types before base)
    if (Property->IsA<FInterfaceProperty>()) return true;
    if (Property->IsA<FClassProperty>()) return true;
    if (Property->IsA<FSoftClassProperty>()) return true;
    if (Property->IsA<FSoftObjectProperty>()) return true;
    if (Property->IsA<FObjectPropertyBase>()) return true;

    // Struct types
    if (Property->IsA<FStructProperty>()) return true;

    // Delegate types
    if (Property->IsA<FDelegateProperty>()) return true;
    if (Property->IsA<FMulticastDelegateProperty>()) return true;

    // Field path
    if (Property->IsA<FFieldPathProperty>()) return true;

    // Anything else is not representable as a blueprint pin
    return false;
}

// Note that new objects can be created from other threads, but we only touch this map when creating dynamic classes,
// so we do not need an explicit mutex to guard the access to it during class initialization
static TMap<UClass*, FDynamicClassConstructionData> DynamicClassConstructionData;

UClass* FSuziePluginModule::FindOrCreateClass(FDynamicClassGenerationContext& Context, const FString& ClassPath)
{
    // Return existing class if exists
    UClass* NewClass = FindObject<UClass>(nullptr, *ClassPath);

    // If class already exists and is not pending constructed, we do not need to do anything
    if (NewClass && !Context.ClassesPendingConstruction.Contains(NewClass))
    {
        return NewClass;
    }

    // If we have not created the class yet, create it now
    if (NewClass == nullptr)
    {
        NewClass = FindOrCreateUnregisteredClass(Context, ClassPath);
        if (NewClass == nullptr)
        {
            UE_LOG(LogSuzie, Warning, TEXT("Failed to create dynamic class: %s"), *ClassPath);
            return nullptr;
        }
    }

    // Remove the class from the pending construction set to prevent possible re-entry
    Context.ClassesPendingConstruction.Remove(NewClass);

    // Construct the parent class first, then re-inherit its properties size, alignment and field count
    if (UClass* ParentClass = NewClass->GetSuperClass())
    {
        FindOrCreateClass(Context, ParentClass->GetPathName());
        NewClass->SetPropertiesSize(ParentClass->GetStructureSize());
        NewClass->MinAlignment = ParentClass->GetMinAlignment();
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
        NewClass->TotalFieldCount = ParentClass->TotalFieldCount;
#endif
    }

    const TSharedPtr<FJsonObject> ClassDefinition = Context.GlobalObjectMap->GetObjectField(ClassPath);

    TArray<const FProperty*> PropertiesWithDestructor;
    TArray<const FProperty*> PropertiesWithConstructor;
    FArchive EmptyPropertyLinkArchive;

    // Add properties to the class
    const TArray<TSharedPtr<FJsonValue>>& Properties = ClassDefinition->GetArrayField(TEXT("properties"));
    for (const TSharedPtr<FJsonValue>& PropertyDescriptor : Properties)
    {
        // We want all properties to be editable and blueprint assignable. Blueprint visibility is
        // conditionally widened in BuildProperty based on the property type and CPF_Edit/CPF_EditConst flags.
        const EPropertyFlags ExtraPropertyFlags = CPF_Edit | CPF_BlueprintAssignable;
        if (FProperty* CreatedProperty = AddPropertyToStruct(Context, NewClass, PropertyDescriptor->AsObject(), ExtraPropertyFlags))
        {
            // Because this is a native class, we have to link the property offset manually here rather than expecting StaticLink to do it for us
            NewClass->PropertiesSize = CreatedProperty->Link(EmptyPropertyLinkArchive);
            NewClass->MinAlignment = FMath::Max(NewClass->MinAlignment, CreatedProperty->GetMinAlignment());
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
            // Added in 5.5, needs to be incremented for each new property added to the class
            NewClass->TotalFieldCount++;
#endif

            // Add property into the constructor/destructor lists based on its flags
            if (!CreatedProperty->HasAnyPropertyFlags(CPF_IsPlainOldData | CPF_NoDestructor))
            {
                PropertiesWithDestructor.Add(CreatedProperty);
            }
            if (!CreatedProperty->HasAnyPropertyFlags(CPF_ZeroConstructor))
            {
                PropertiesWithConstructor.Add(CreatedProperty);
            }
        }
    }

    // Add functions to the class
    const TArray<TSharedPtr<FJsonValue>>& Children = ClassDefinition->GetArrayField(TEXT("children"));
    for (const TSharedPtr<FJsonValue>& FunctionObjectPathValue : Children)
    {
        FString ChildPath = FunctionObjectPathValue->AsString();
        const TSharedPtr<FJsonObject> ChildObject = Context.GlobalObjectMap->GetObjectField(ChildPath);
        if (ChildObject && ChildObject->GetStringField(TEXT("type")) == TEXT("Function"))
        {
            AddFunctionToClass(Context, NewClass, ChildPath);
        }
    }

    // Add implemented interfaces, so interface functions can be found and ImplementsInterface works.
    // Only dynamic interfaces: native ones have C++ thunks that need an interface address we can't provide
    const TArray<TSharedPtr<FJsonValue>>* InterfaceDefinitions = nullptr;
    if (ClassDefinition->TryGetArrayField(TEXT("interfaces"), InterfaceDefinitions))
    {
        for (const TSharedPtr<FJsonValue>& InterfaceDefinitionValue : *InterfaceDefinitions)
        {
            const FString InterfaceClassPath = InterfaceDefinitionValue->AsObject()->GetStringField(TEXT("class"));
            UClass* InterfaceClass = FindOrCreateClass(Context, InterfaceClassPath);
            if (InterfaceClass && DynamicClassConstructionData.Contains(InterfaceClass) && !NewClass->ImplementsInterface(InterfaceClass))
            {
                // Implemented by K2 so native interface casts return null instead of a bogus address
                NewClass->Interfaces.Emplace(InterfaceClass, 0, true);
            }
        }
    }

    // Mark all dynamic classes as blueprintable and blueprint types, otherwise we will not be able to use them
    NewClass->SetMetaData(FBlueprintMetadata::MD_AllowableBlueprintVariableType, TEXT("true"));
    NewClass->SetMetaData(FBlueprintMetadata::MD_IsBlueprintBase, TEXT("true"));

    if (NewClass->IsChildOf<UActorComponent>())
    {
        NewClass->SetMetaData(FBlueprintMetadata::MD_BlueprintSpawnableComponent, TEXT("true"));
    }

    // Bind parent class to this class and link properties to calculate their runtime derived data
    NewClass->Bind();
    NewClass->StaticLink();
    NewClass->SetSparseClassDataStruct(NewClass->GetSparseClassDataArchetypeStruct());

    // If we have properties that need destructor call, we add a synthetic property of custom type to DestructorLink
    if (PropertiesWithDestructor.Num() > 0)
    {
        FProperty* DestructorCallProperty = new FDynamicClassDestructorCallProperty(NewClass, PropertiesWithDestructor);
        DestructorCallProperty->DestructorLinkNext = NewClass->DestructorLink;
        NewClass->DestructorLink = DestructorCallProperty;
    }

    // Stash the properties that need to be constructed on the class data so polymorphic constructor can access them easily
    FDynamicClassConstructionData& ClassConstructionData = DynamicClassConstructionData.FindOrAdd(NewClass);
    ClassConstructionData.PropertiesToConstruct = PropertiesWithConstructor;

    const FString ClassDefaultObjectPath = ClassDefinition->GetStringField(TEXT("class_default_object"));
    
    // Class default object can be created at this point
    Context.ClassesPendingFinalization.Add(NewClass, ClassDefaultObjectPath);
    
    return NewClass;
}

UScriptStruct* FSuziePluginModule::FindOrCreateScriptStruct(FDynamicClassGenerationContext& Context, const FString& StructPath)
{
    // Check if we have already created this struct
    if (UScriptStruct* ExistingScriptStruct = FindObject<UScriptStruct>(nullptr, *StructPath))
    {
        return ExistingScriptStruct;
    }

    const TSharedPtr<FJsonObject> StructDefinition = Context.GlobalObjectMap->GetObjectField(StructPath);
    checkf(StructDefinition.IsValid(), TEXT("Failed to find script struct object by path %s"), *StructPath);
    
    const FString ObjectType = StructDefinition->GetStringField(TEXT("type"));
    checkf(ObjectType == TEXT("ScriptStruct"), TEXT("FindOrCreateScriptStruct expected ScriptStruct object %s, got object of type %s"), *StructPath, *ObjectType);

    // Resolve parent struct for this struct before we attempt to create this struct
    UScriptStruct* SuperScriptStruct = nullptr;
    FString ParentStructPath;
    if (StructDefinition->TryGetStringField(TEXT("super_struct"), ParentStructPath))
    {
        SuperScriptStruct = FindOrCreateScriptStruct(Context, ParentStructPath);
        if (SuperScriptStruct == nullptr)
        {
            UE_LOG(LogSuzie, Error, TEXT("Parent script struct not found: %s"), *ParentStructPath);
            return nullptr;
        }
    }
    
    FString PackageName;
    FString ObjectName;
    ParseObjectPath(StructPath, PackageName, ObjectName);

    // Create a package for the struct or reuse the existing package. Make sure it's marked as Native package
    UPackage* Package = FindOrCreatePackage(Context, PackageName);
    
    UScriptStruct* NewStruct = NewObject<UScriptStruct>(Package, *ObjectName, RF_Public | RF_MarkAsRootSet);

    // Set super script struct and copy inheritable flags first if this struct has a parent (most structs do not)
    if (SuperScriptStruct != nullptr)
    {
        NewStruct->SetSuperStruct(SuperScriptStruct);
        NewStruct->StructFlags = (EStructFlags) ((int32)NewStruct->StructFlags | (SuperScriptStruct->StructFlags & STRUCT_Inherit));
    }

    // Note that only flags that are set manually (e.g. non-computed flags) should be listed here
    static const TArray<TPair<FString, EStructFlags>> StructFlagNameLookup = {
        MakeTuple(FString(TEXT("STRUCT_Atomic")), STRUCT_Atomic),
        MakeTuple(FString(TEXT("STRUCT_Immutable")), STRUCT_Immutable),
    };

    // Convert struct flag names to the struct flags bitmask
    const TSet<FString> StructFlagNames = ParseFlags(StructDefinition->GetStringField(TEXT("struct_flags")));
    for (const auto& [StructFlagName, StructFlagBit] : StructFlagNameLookup)
    {
        if (StructFlagNames.Contains(StructFlagName))
        {
            NewStruct->StructFlags = (EStructFlags)((int32)NewStruct->StructFlags | StructFlagBit);
        }
    }

    // Initialize properties for the struct
    TArray<TSharedPtr<FJsonValue>> Properties = StructDefinition->GetArrayField(TEXT("properties"));
    for (const TSharedPtr<FJsonValue>& PropertyDescriptor : Properties)
    {
        // We want all properties to be editable and blueprint assignable. Blueprint visibility is
        // conditionally widened in BuildProperty based on the property type and CPF_Edit/CPF_EditConst flags.
        const EPropertyFlags ExtraPropertyFlags = CPF_Edit | CPF_BlueprintAssignable;
        AddPropertyToStruct(Context, NewStruct, PropertyDescriptor->AsObject(), ExtraPropertyFlags);
    }
    
    // Mark all dynamic script structs as blueprint types
    NewStruct->SetMetaData(FBlueprintMetadata::MD_AllowableBlueprintVariableType, TEXT("true"));

    // Bind the newly created struct and link it to assign property offsets and calculate the size
    NewStruct->Bind();
    NewStruct->PrepareCppStructOps();
    NewStruct->StaticLink(true);

    // The engine does not gracefully handle empty structs, so force the struct size to be at least one byte
    if (NewStruct->GetPropertiesSize() == 0)
    {
        NewStruct->MinAlignment = 1;
        NewStruct->SetPropertiesSize(1);
    }

    // If an ancestor struct has CppStructOps (e.g. FTableRowBase with virtual functions and a vtable pointer),
    // we need to create synthetic CppStructOps for this dynamic struct. Without this, the vtable pointer at offset 0
    // would never be initialized, causing crashes when the engine calls virtual methods like OnDataTableChanged().
    UScriptStruct::ICppStructOps* AncestorCppStructOps = FindNearestAncestorCppStructOps(NewStruct);
    SuzieCustomSerializers::FStructSerializeFn CustomSerializeFn = SuzieCustomSerializers::FindStructSerializer(StructPath);

    // A natively serialized game struct often keeps its data in unreflected members (e.g. mod.io's int64 IDs, or a color behind a
    // TSharedPtr), so the reflected properties undersize it. Its hand-written serializer writes into that storage, so give the
    // struct the game's real size and alignment
    if (CustomSerializeFn)
    {
        int32 GameSize = 0;
        int32 GameAlignment = 0;
        if (StructDefinition->TryGetNumberField(TEXT("properties_size"), GameSize) && GameSize > NewStruct->GetPropertiesSize())
        {
            NewStruct->SetPropertiesSize(GameSize);
        }
        if (StructDefinition->TryGetNumberField(TEXT("min_alignment"), GameAlignment) && GameAlignment > NewStruct->GetMinAlignment())
        {
            NewStruct->MinAlignment = GameAlignment;
        }
    }
    if (AncestorCppStructOps || CustomSerializeFn)
    {
        // Ensure PropertiesSize is aligned so that GetStructureSize() == PropertiesSize
        // This is required because InitializeStruct checks: Stride == CppStructOps.GetSize() && PropertiesSize == CppStructOps.GetSize()
        const int32 AlignedSize = NewStruct->GetStructureSize();
        if (NewStruct->GetPropertiesSize() != AlignedSize)
        {
            NewStruct->SetPropertiesSize(AlignedSize);
        }

#if ENGINE_MAJOR_VERSION == 4
        // UE4 keys deferred struct ops by the struct's short name
        UScriptStruct::DeferCppStructOps(NewStruct->GetFName(),
            new FDynamicStructCppStructOps(
                NewStruct->GetPropertiesSize(),
                NewStruct->GetMinAlignment(),
                AncestorCppStructOps,
                NewStruct,
                CustomSerializeFn
            ));
#elif ENGINE_MAJOR_VERSION > 5 || (ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 7)
        FTopLevelAssetPath StructAssetPath(Package->GetFName(), *ObjectName);
        UScriptStruct::DeferCppStructOps(StructAssetPath,
            FDynamicStructCppStructOps::Create(
                NewStruct->GetPropertiesSize(),
                NewStruct->GetMinAlignment(),
                AncestorCppStructOps,
                NewStruct,
                CustomSerializeFn
            ));
#else
        FTopLevelAssetPath StructAssetPath(Package->GetFName(), *ObjectName);
        UScriptStruct::DeferCppStructOps(StructAssetPath,
            new FDynamicStructCppStructOps(
                NewStruct->GetPropertiesSize(),
                NewStruct->GetMinAlignment(),
                AncestorCppStructOps,
                NewStruct,
                CustomSerializeFn
            ));
#endif

        // Reset and re-prepare so PrepareCppStructOps picks up our deferred synthetic CppStructOps
        // (and, when CustomSerializeFn is set, flags the struct STRUCT_SerializeNative so the engine
        // routes its cooked bytes through the hand-written serializer instead of the reflected path)
        NewStruct->ClearCppStructOps();
        NewStruct->PrepareCppStructOps();

        if (CustomSerializeFn)
        {
            UE_LOG(LogSuzie, Log, TEXT("Installed hand-written binary serializer for natively-serialized struct '%s' (size=%d)"),
                *StructPath, NewStruct->GetPropertiesSize());
        }
        else
        {
            UE_LOG(LogSuzie, Verbose, TEXT("Installed synthetic CppStructOps for struct '%s' (ancestor has vtable, size=%d)"),
                *ObjectName, NewStruct->GetPropertiesSize());
        }
    }
    
    UE_LOG(LogSuzie, Verbose, TEXT("Created struct: %s"), *ObjectName);

    // Struct properties using this struct can be created at this point
    return NewStruct;
}

UEnum* FSuziePluginModule::FindOrCreateEnum(FDynamicClassGenerationContext& Context, const FString& EnumPath)
{
    // Check if we have already created this enum
    if (UEnum* ExistingEnum = FindObject<UEnum>(nullptr, *EnumPath))
    {
        return ExistingEnum;
    }

    const TSharedPtr<FJsonObject> EnumDefinition = Context.GlobalObjectMap->GetObjectField(EnumPath);
    checkf(EnumDefinition.IsValid(), TEXT("Failed to find enum object by path %s"), *EnumPath);
    
    const FString ObjectType = EnumDefinition->GetStringField(TEXT("type"));
    checkf(ObjectType == TEXT("Enum"), TEXT("FindOrCreateEnum expected Enum object %s, got object of type %s"), *EnumPath, *ObjectType);

    FString PackageName;
    FString ObjectName;
    ParseObjectPath(EnumPath, PackageName, ObjectName);

    // Create a package for the struct or reuse the existing package. Make sure it's marked as Native package
    UPackage* Package = FindOrCreatePackage(Context, PackageName);
    
    UEnum* NewEnum = NewObject<UEnum>(Package, *ObjectName, RF_Public | RF_MarkAsRootSet);

    // Set CppType. It is generally not used by the engine, but is useful to determine whenever enum is namespaced or not for CppForm deduction
    NewEnum->CppType = EnumDefinition->GetStringField(TEXT("cpp_type"));

    TArray<TPair<FName, int64>> EnumNames;
    bool bContainsFullyQualifiedNames = false;

    // Parse enum constant names and values
    TArray<TSharedPtr<FJsonValue>> EnumNameJsonEntries = EnumDefinition->GetArrayField(TEXT("names"));
    for (const TSharedPtr<FJsonValue>& EnumNameAndValueArrayValue : EnumNameJsonEntries)
    {
        const TArray<TSharedPtr<FJsonValue>>& EnumNameAndValueArray = EnumNameAndValueArrayValue->AsArray();
        if (EnumNameAndValueArray.Num() == 2)
        {
            const FString EnumConstantName = EnumNameAndValueArray[0]->AsString();
            // TODO: Using numbers to represent enumeration values is not safe, large int64 values cannot be adequately represented as json double precision numbers
            const int64 EnumConstantValue = EnumNameAndValueArray[1]->AsNumber();

            EnumNames.Add(MakeTuple(FName(*EnumConstantName), EnumConstantValue));
            bContainsFullyQualifiedNames |= EnumConstantName.Contains(TEXT("::"));
        }
    }

    // TODO: CppForm and Flags are not currently dumped, but we can assume flags None for most enums and guess CppForm based on names and CppType
    const bool bCppTypeIsNamespaced = NewEnum->CppType.Contains(TEXT("::"));
    const UEnum::ECppForm EnumCppForm = bContainsFullyQualifiedNames ? (bCppTypeIsNamespaced ? UEnum::ECppForm::Namespaced : UEnum::ECppForm::EnumClass) : UEnum::ECppForm::Regular;
    const EEnumFlags EnumFlags = EEnumFlags::None;

    // We do not need to generate _MAX key because it will always be present in the enum definition
    NewEnum->SetEnums(EnumNames, EnumCppForm, EnumFlags, false);

    // Mark all dynamic enums as blueprint types
    NewEnum->SetMetaData(*FBlueprintMetadata::MD_AllowableBlueprintVariableType.ToString(), TEXT("true"));
    
    UE_LOG(LogSuzie, Verbose, TEXT("Created enum: %s"), *ObjectName);

    return NewEnum;
}

UFunction* FSuziePluginModule::FindOrCreateFunction(FDynamicClassGenerationContext& Context, const FString& FunctionPath)
{
    // Check if the function already exists
    if (UFunction* ExistingFunction = FindObject<UFunction>(nullptr, *FunctionPath))
    {
        return ExistingFunction;
    }
    
    FString ClassPathOrPackageName;
    FString ObjectName;
    ParseObjectPath(FunctionPath, ClassPathOrPackageName, ObjectName);

    // Function can be outered either to a class or to a package, we can decide based on whenever there is a separator in the path
    UObject* FunctionOuterObject;
    int32 PackageNameSeparatorIndex{};
    if (ClassPathOrPackageName.FindChar('.', PackageNameSeparatorIndex))
    {
        // This is a class path because it is at least two levels deep. We do not need our outer to be registered, just to exist
        FunctionOuterObject = FindOrCreateUnregisteredClass(Context, ClassPathOrPackageName);
        if (FunctionOuterObject == nullptr)
        {
            UE_LOG(LogSuzie, Warning, TEXT("Skipping function %s: outer class %s could not be created (likely a re-entry cycle)"), *FunctionPath, *ClassPathOrPackageName);
            return nullptr;
        }
    }
    else
    {
        // This is a package and this function is a top level function (most likely a delegate signature)
        FunctionOuterObject = FindOrCreatePackage(Context, ClassPathOrPackageName);
    }

    // Check if the function already exists in its parent object
    if (UFunction* ExistingFunction = FindObjectFast<UFunction>(FunctionOuterObject, *ObjectName))
    {
        return ExistingFunction;
    }

    // Note that only flags that are set manually (e.g. non-computed flags) should be listed here
    static const TArray<TPair<FString, EFunctionFlags>> FunctionFlagNameLookup = {
        MakeTuple(FString(TEXT("FUNC_Final")), FUNC_Final),
        MakeTuple(FString(TEXT("FUNC_BlueprintAuthorityOnly")), FUNC_BlueprintAuthorityOnly),
        MakeTuple(FString(TEXT("FUNC_BlueprintCosmetic")), FUNC_BlueprintCosmetic),
        MakeTuple(FString(TEXT("FUNC_Net")), FUNC_Net),
        MakeTuple(FString(TEXT("FUNC_NetReliable")), FUNC_NetReliable),
        MakeTuple(FString(TEXT("FUNC_NetRequest")), FUNC_NetRequest),
        MakeTuple(FString(TEXT("FUNC_Exec")), FUNC_Exec),
        MakeTuple(FString(TEXT("FUNC_Event")), FUNC_Event),
        MakeTuple(FString(TEXT("FUNC_NetResponse")), FUNC_NetResponse),
        MakeTuple(FString(TEXT("FUNC_Static")), FUNC_Static),
        MakeTuple(FString(TEXT("FUNC_NetMulticast")), FUNC_NetMulticast),
        MakeTuple(FString(TEXT("FUNC_UbergraphFunction")), FUNC_UbergraphFunction),
        MakeTuple(FString(TEXT("FUNC_MulticastDelegate")), FUNC_MulticastDelegate),
        MakeTuple(FString(TEXT("FUNC_Public")), FUNC_Public),
        MakeTuple(FString(TEXT("FUNC_Private")), FUNC_Private),
        MakeTuple(FString(TEXT("FUNC_Protected")), FUNC_Protected),
        MakeTuple(FString(TEXT("FUNC_Delegate")), FUNC_Delegate),
        MakeTuple(FString(TEXT("FUNC_NetServer")), FUNC_NetServer),
        MakeTuple(FString(TEXT("FUNC_NetClient")), FUNC_NetClient),
        MakeTuple(FString(TEXT("FUNC_BlueprintCallable")), FUNC_BlueprintCallable),
        MakeTuple(FString(TEXT("FUNC_BlueprintEvent")), FUNC_BlueprintEvent),
        MakeTuple(FString(TEXT("FUNC_BlueprintPure")), FUNC_BlueprintPure),
        MakeTuple(FString(TEXT("FUNC_EditorOnly")), FUNC_EditorOnly),
        MakeTuple(FString(TEXT("FUNC_Const")), FUNC_Const),
        MakeTuple(FString(TEXT("FUNC_NetValidate")), FUNC_NetValidate),
        MakeTuple(FString(TEXT("FUNC_HasOutParms")), FUNC_HasOutParms),
        MakeTuple(FString(TEXT("FUNC_HasDefaults")), FUNC_HasDefaults),
    };

    const TSharedPtr<FJsonObject> FunctionDefinition = Context.GlobalObjectMap->GetObjectField(FunctionPath);
    checkf(FunctionDefinition.IsValid(), TEXT("Failed to find function object by path %s"), *FunctionPath);
    
    const FString ObjectType = FunctionDefinition->GetStringField(TEXT("type"));
    checkf(ObjectType == TEXT("Function"), TEXT("FindOrCreateFunction expected Function object %s, got object of type %s"), *FunctionPath, *ObjectType);
    
    // Convert struct flag names to the struct flags bitmask
    const TSet<FString> FunctionFlagNames = ParseFlags(FunctionDefinition->GetStringField(TEXT("function_flags")));
    EFunctionFlags FunctionFlags = FUNC_None;
    for (const auto& [FunctionFlagName, FunctionFlagBit] : FunctionFlagNameLookup)
    {
        if (FunctionFlagNames.Contains(FunctionFlagName))
        {
            FunctionFlags |= FunctionFlagBit;
        }
    }

    // Have to temporarily mark the function as RF_ArchetypeObject to be able to create functions with UPackage as outer
    // Delegate signature functions must be USparseDelegateFunction so that FMulticastSparseDelegateProperty::CastChecked succeeds.
    // USparseDelegateFunction IS-A UFunction so all other code continues to work unmodified.
    UFunction* NewFunction;
    if (ObjectName.EndsWith(TEXT("__DelegateSignature")))
    {
        NewFunction = NewObject<USparseDelegateFunction>(FunctionOuterObject, *ObjectName, RF_Public | RF_MarkAsRootSet | RF_ArchetypeObject);
    }
    else
    {
        NewFunction = NewObject<UFunction>(FunctionOuterObject, *ObjectName, RF_Public | RF_MarkAsRootSet | RF_ArchetypeObject);
    }
    NewFunction->ClearFlags(RF_ArchetypeObject);
    NewFunction->FunctionFlags |= FunctionFlags;

    // Since this function is not marked as Native, we have to initialize Script bytecode for it
    // Most basic valid kismet bytecode for a function would be EX_Return EX_Nothing EX_EndOfScript, so generate that
    NewFunction->Script.Append({EX_Return, EX_Nothing, EX_EndOfScript});

    // Create function parameter properties (and function return value property)
    TArray<TSharedPtr<FJsonValue>> Properties = FunctionDefinition->GetArrayField(TEXT("properties"));
    for (const TSharedPtr<FJsonValue>& PropertyDescriptor : Properties)
    {
        AddPropertyToStruct(Context, NewFunction, PropertyDescriptor->AsObject());
    }

    // This function will always be linked as a last element of the list, so it has no next element
    NewFunction->Next = nullptr;

    // Bind the function and calculate property layout and function locals size
    NewFunction->Bind();
    NewFunction->StaticLink(true);

    // Do some tagging of the function for convenience based on parameter types and names
    for (TFieldIterator<FProperty> PropertyIterator(NewFunction); PropertyIterator; ++PropertyIterator)
    {
        const FProperty* Property = *PropertyIterator;
        if (!Property->HasAllPropertyFlags(CPF_Parm) || Property->HasAnyPropertyFlags(CPF_ReturnParm)) continue;

        // Object properties called WorldContext/WorldContextObject are automatically tagged as world context for convenience
        if (Property->IsA<FObjectProperty>() && (Property->GetFName() == TEXT("WorldContext") || Property->GetFName() == TEXT("WorldContextObject")))
        {
            NewFunction->SetMetaData(FBlueprintMetadata::MD_WorldContext, *Property->GetName());
        }
        // Latent Info struct parameter properties should always be tagged as LatentInfo and indicate async BP functions
        if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property); StructProperty && StructProperty->Struct == FLatentActionInfo::StaticStruct())
        {
            NewFunction->SetMetaData(FBlueprintMetadata::MD_LatentInfo, *Property->GetName());
            NewFunction->SetMetaData(FBlueprintMetadata::MD_Latent, TEXT("true"));
        }
    }

    UE_LOG(LogSuzie, VeryVerbose, TEXT("Created function %s in outer %s"), *ObjectName, *FunctionOuterObject->GetName());
    return NewFunction;
}

void FSuziePluginModule::ParseObjectPath(const FString& ObjectPath, FString& OutOuterObjectPath, FString& OutObjectName)
{
    int32 ObjectNameSeparatorIndex;
    if (ObjectPath.FindLastChar(':', ObjectNameSeparatorIndex))
    {
        // There is a sub-object separator in the path name, string past it is the object name
        OutOuterObjectPath = ObjectPath.Mid(0, ObjectNameSeparatorIndex);
        OutObjectName = ObjectPath.Mid(ObjectNameSeparatorIndex + 1);
    }
    else if (ObjectPath.FindLastChar('.', ObjectNameSeparatorIndex))
    {
        // This is a top level object (or this is a legacy path), string past the asset name separator is the object name
        OutOuterObjectPath = ObjectPath.Mid(0, ObjectNameSeparatorIndex);
        OutObjectName = ObjectPath.Mid(ObjectNameSeparatorIndex + 1);
    }
    else
    {
        // This is a top level object (UPackage) name
        OutOuterObjectPath = TEXT("");
        OutObjectName = ObjectPath;
    }
}

TSet<FString> FSuziePluginModule::ParseFlags(const FString& Flags)
{
    TArray<FString> FlagsArray;
    Flags.ParseIntoArray(FlagsArray, TEXT(" | "), true);
    TSet<FString> ReturnFlags;
    for (auto Flag : FlagsArray) ReturnFlags.Add(Flag);
    return ReturnFlags;
}

FProperty* FSuziePluginModule::AddPropertyToStruct(FDynamicClassGenerationContext& Context, UStruct* Struct, const TSharedPtr<FJsonObject>& PropertyJson, const EPropertyFlags ExtraPropertyFlags)
{
    if (FProperty* NewProperty = BuildProperty(Context, Struct, PropertyJson, ExtraPropertyFlags))
    {
        // This property will always be linked as a last element of the list, so it has no next element
        NewProperty->Next = nullptr;

        // Link new property to the end of the linked property list
        if (Struct->ChildProperties != nullptr)
        {
            FField* CurrentProperty = Struct->ChildProperties;
            while (CurrentProperty->Next)
            {
                CurrentProperty = CurrentProperty->Next;
            }
            CurrentProperty->Next = NewProperty;
        }
        else
        {
            // This is the first property in the struct, assign it as a head of the linked property list
            Struct->ChildProperties = NewProperty;
        }
        UE_LOG(LogSuzie, VeryVerbose, TEXT("Added property %s to struct %s"), *NewProperty->GetName(), *Struct->GetName());
        return NewProperty;
    }
    return nullptr;
}

void FSuziePluginModule::AddFunctionToClass(FDynamicClassGenerationContext& Context, UClass* Class, const FString& FunctionPath, const EFunctionFlags ExtraFunctionFlags)
{
    if (UFunction* NewFunction = FindOrCreateFunction(Context, FunctionPath))
    {
        // Append additional flags to the function
        NewFunction->FunctionFlags |= ExtraFunctionFlags;
        
        // This function will always be linked as a last element of the list, so it has no next element
        NewFunction->Next = nullptr;
    
        // Link new function to the end of the linked property list
        if (Class->Children != nullptr)
        {
            UField* CurrentFunction = Class->Children;
            while (CurrentFunction->Next)
            {
                CurrentFunction = CurrentFunction->Next;
            }
            CurrentFunction->Next = NewFunction;
        }
        else
        {
            // This is the first function in the class, assign it as a head of the linked function list
            Class->Children = NewFunction;
        }

        // Add the function to the function lookup for the class
        Class->AddFunctionToFunctionMap(NewFunction, NewFunction->GetFName());

        UE_LOG(LogSuzie, VeryVerbose, TEXT("Added function %s to class %s"), *NewFunction->GetName(), *Class->GetName());
    }
}

FProperty* FSuziePluginModule::BuildProperty(FDynamicClassGenerationContext& Context, FFieldVariant Owner, const TSharedPtr<FJsonObject>& PropertyJson, EPropertyFlags ExtraPropertyFlags)
{
    // Note that only flags that are set manually (e.g. non-computed flags) should be listed here
    static const TArray<TPair<FString, EPropertyFlags>> PropertyFlagNameLookup = {
        MakeTuple(FString(TEXT("CPF_Edit")), CPF_Edit),
        MakeTuple(FString(TEXT("CPF_ConstParm")), CPF_ConstParm),
        MakeTuple(FString(TEXT("CPF_BlueprintVisible")), CPF_BlueprintVisible),
        MakeTuple(FString(TEXT("CPF_ExportObject")), CPF_ExportObject),
        MakeTuple(FString(TEXT("CPF_BlueprintReadOnly")), CPF_BlueprintReadOnly),
        MakeTuple(FString(TEXT("CPF_Net")), CPF_Net),
        MakeTuple(FString(TEXT("CPF_EditFixedSize")), CPF_EditFixedSize),
        MakeTuple(FString(TEXT("CPF_Parm")), CPF_Parm),
        MakeTuple(FString(TEXT("CPF_OutParm")), CPF_OutParm),
        MakeTuple(FString(TEXT("CPF_ReturnParm")), CPF_ReturnParm),
        MakeTuple(FString(TEXT("CPF_DisableEditOnTemplate")), CPF_DisableEditOnTemplate),
#if ENGINE_MAJOR_VERSION >= 5
        MakeTuple(FString(TEXT("CPF_NonNullable")), CPF_NonNullable),
#endif
        MakeTuple(FString(TEXT("CPF_Transient")), CPF_Transient),
        MakeTuple(FString(TEXT("CPF_DisableEditOnInstance")), CPF_DisableEditOnInstance),
        MakeTuple(FString(TEXT("CPF_EditConst")), CPF_EditConst),
        MakeTuple(FString(TEXT("CPF_DisableEditOnInstance")), CPF_DisableEditOnInstance),
        MakeTuple(FString(TEXT("CPF_InstancedReference")), CPF_InstancedReference),
        MakeTuple(FString(TEXT("CPF_DuplicateTransient")), CPF_DuplicateTransient),
        MakeTuple(FString(TEXT("CPF_SaveGame")), CPF_SaveGame),
        MakeTuple(FString(TEXT("CPF_NoClear")), CPF_NoClear),
        MakeTuple(FString(TEXT("CPF_SaveGame")), CPF_SaveGame),
        MakeTuple(FString(TEXT("CPF_ReferenceParm")), CPF_ReferenceParm),
        MakeTuple(FString(TEXT("CPF_BlueprintAssignable")), CPF_BlueprintAssignable),
        MakeTuple(FString(TEXT("CPF_Deprecated")), CPF_Deprecated),
        MakeTuple(FString(TEXT("CPF_RepSkip")), CPF_RepSkip),
        MakeTuple(FString(TEXT("CPF_Deprecated")), CPF_Deprecated),
        MakeTuple(FString(TEXT("CPF_RepNotify")), CPF_RepNotify),
        MakeTuple(FString(TEXT("CPF_Interp")), CPF_Interp),
        MakeTuple(FString(TEXT("CPF_NonTransactional")), CPF_NonTransactional),
        MakeTuple(FString(TEXT("CPF_EditorOnly")), CPF_EditorOnly),
        MakeTuple(FString(TEXT("CPF_AutoWeak")), CPF_AutoWeak),
        // CPF_ContainsInstancedReference is actually computed, but it is set by the compiler and not in runtime,
        // so we need to either carry it over (like we do here), or manually set it on container properties when their
        // elements have CPF_ContainsInstancedReference
        MakeTuple(FString(TEXT("CPF_ContainsInstancedReference")), CPF_ContainsInstancedReference),
        MakeTuple(FString(TEXT("CPF_AssetRegistrySearchable")), CPF_AssetRegistrySearchable),
        MakeTuple(FString(TEXT("CPF_SimpleDisplay")), CPF_SimpleDisplay),
        MakeTuple(FString(TEXT("CPF_AdvancedDisplay")), CPF_AdvancedDisplay),
        MakeTuple(FString(TEXT("CPF_Protected")), CPF_Protected),
        MakeTuple(FString(TEXT("CPF_BlueprintCallable")), CPF_BlueprintCallable),
        MakeTuple(FString(TEXT("CPF_BlueprintAuthorityOnly")), CPF_BlueprintAuthorityOnly),
        MakeTuple(FString(TEXT("CPF_TextExportTransient")), CPF_TextExportTransient),
        MakeTuple(FString(TEXT("CPF_NonPIEDuplicateTransient")), CPF_NonPIEDuplicateTransient),
        MakeTuple(FString(TEXT("CPF_PersistentInstance")), CPF_PersistentInstance),
        MakeTuple(FString(TEXT("CPF_UObjectWrapper")), CPF_UObjectWrapper),
        MakeTuple(FString(TEXT("CPF_NativeAccessSpecifierPublic")), CPF_NativeAccessSpecifierPublic),
        MakeTuple(FString(TEXT("CPF_NativeAccessSpecifierProtected")), CPF_NativeAccessSpecifierProtected),
        MakeTuple(FString(TEXT("CPF_NativeAccessSpecifierPrivate")), CPF_NativeAccessSpecifierPrivate),
        MakeTuple(FString(TEXT("CPF_SkipSerialization")), CPF_SkipSerialization),
#if (ENGINE_MAJOR_VERSION >= 5 && ENGINE_MINOR_VERSION >= 5)
        // Added in 5.5, allows references to the current object from within the property
        MakeTuple(FString(TEXT("CPF_AllowSelfReference")), CPF_AllowSelfReference),
#endif
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 6
        MakeTuple(FString(TEXT("CPF_RequiredParm")), CPF_RequiredParm),
        MakeTuple(FString(TEXT("CPF_TObjectPtr")), CPF_TObjectPtr),
#endif
        // This is set automatically for most property types, but Kismet Compiler also tags properties with this manually so carry over the flag just in case
        MakeTuple(FString(TEXT("CPF_HasGetValueTypeHash")), CPF_HasGetValueTypeHash),
    };

    // Convert struct flag names to the struct flags bitmask
    const TSet<FString> PropertyFlagNames = ParseFlags(PropertyJson->GetStringField(TEXT("flags")));
    EPropertyFlags PropertyFlags = ExtraPropertyFlags;
    for (const auto& [PropertyFlagName, PropertyFlagBit] : PropertyFlagNameLookup)
    {
        if (PropertyFlagNames.Contains(PropertyFlagName))
        {
            PropertyFlags |= PropertyFlagBit;
        }
    }

    const FString PropertyName = PropertyJson->GetStringField(TEXT("name"));
    const FString PropertyType = PropertyJson->GetStringField(TEXT("type"));

    FProperty* NewProperty = CastField<FProperty>(FField::Construct(FName(*PropertyType), Owner, FName(*PropertyName), RF_Public));
    if (NewProperty == nullptr)
    {
        UE_LOG(LogSuzie, Warning, TEXT("Failed to create property of type %s: not supported"), *PropertyType);
        return nullptr;
    }
    
    NewProperty->ArrayDim = PropertyJson->GetIntegerField(TEXT("array_dim"));
    NewProperty->PropertyFlags |= PropertyFlags;

    if (FObjectPropertyBase* ObjectPropertyBase = CastField<FObjectPropertyBase>(NewProperty))
    {
        UClass* PropertyClass = FindOrCreateUnregisteredClass(Context, *PropertyJson->GetStringField(TEXT("property_class")));
        // Fall back to UObject class if property class could not be found
        ObjectPropertyBase->PropertyClass = PropertyClass ? PropertyClass : UObject::StaticClass();
        
        // Class properties additionally define MetaClass value
        if (FClassProperty* ClassProperty = CastField<FClassProperty>(NewProperty))
        {
            UClass* MetaClass = FindOrCreateUnregisteredClass(Context, *PropertyJson->GetStringField(TEXT("meta_class")));
            // Fall back to UObject meta-class if meta-class could not be found
            ClassProperty->MetaClass = MetaClass ? MetaClass : UObject::StaticClass();
        }
        else if (FSoftClassProperty* SoftClassProperty = CastField<FSoftClassProperty>(NewProperty))
        {
            UClass* MetaClass = FindOrCreateUnregisteredClass(Context, *PropertyJson->GetStringField(TEXT("meta_class")));
            // Fall back to UObject meta-class if meta-class could not be found
            SoftClassProperty->MetaClass = MetaClass ? MetaClass : UObject::StaticClass();
        }
    }
    else if (FInterfaceProperty* InterfaceProperty = CastField<FInterfaceProperty>(NewProperty))
    {
        UClass* InterfaceClass = FindOrCreateUnregisteredClass(Context, *PropertyJson->GetStringField(TEXT("interface_class")));
        // Fall back to UInterface if interface class could not be found
        InterfaceProperty->InterfaceClass = InterfaceClass ? InterfaceClass : UInterface::StaticClass();
    }
    else if (FStructProperty* StructProperty = CastField<FStructProperty>(NewProperty))
    {
        UScriptStruct* Struct = FindOrCreateScriptStruct(Context, PropertyJson->GetStringField(TEXT("struct")));
        // Fall back to FVector if struct class could not be found
        StructProperty->Struct = Struct ? Struct : TBaseStructure<FVector>::Get();
    }
    else if (FEnumProperty* EnumProperty = CastField<FEnumProperty>(NewProperty))
    {
        UEnum* Enum = FindOrCreateEnum(Context, PropertyJson->GetStringField(TEXT("enum")));
        // Fall back to EMovementMode if enum class could not be found
        EnumProperty->SetEnum(Enum ? Enum : StaticEnum<EMovementMode>());

        FProperty* UnderlyingProp = BuildProperty(Context, EnumProperty, PropertyJson->GetObjectField(TEXT("container")));
        EnumProperty->AddCppProperty(UnderlyingProp);
    }
    else if (FByteProperty* ByteProperty = CastField<FByteProperty>(NewProperty))
    {
        // Not all byte properties are enumerations so this field might not be set or be null
        if (PropertyJson->HasTypedField<EJson::String>(TEXT("enum")))
        {
            UEnum* Enum = FindOrCreateEnum(Context, PropertyJson->GetStringField(TEXT("enum")));
            // Fall back to EMovementMode if enum class could not be found
            ByteProperty->Enum = Enum ? Enum : StaticEnum<EMovementMode>();
        }
    }
    else if (FDelegateProperty* DelegateProperty = CastField<FDelegateProperty>(NewProperty))
    {
        UFunction* SignatureFunction = FindOrCreateFunction(Context, PropertyJson->GetStringField(TEXT("signature_function")));
        // Fall back to FOnTimelineEvent delegate signature in the engine if real delegate signature could not be found
        DelegateProperty->SignatureFunction = SignatureFunction ? SignatureFunction : FindObject<UFunction>(nullptr, TEXT("/Script/Engine.OnTimelineEvent__DelegateSignature"));
    }
    else if (FMulticastDelegateProperty* MulticastDelegateProperty = CastField<FMulticastDelegateProperty>(NewProperty))
    {
        UFunction* SignatureFunction = FindOrCreateFunction(Context, PropertyJson->GetStringField(TEXT("signature_function")));
        // Fall back to FOnTimelineEvent delegate signature in the engine if real delegate signature could not be found
        MulticastDelegateProperty->SignatureFunction = SignatureFunction ? SignatureFunction : FindObject<UFunction>(nullptr, TEXT("/Script/Engine.OnTimelineEvent__DelegateSignature"));

        // Sparse delegate serialization resolves the delegate's owner through the signature
        // function's OwningClassName/DelegateName pair (see FMulticastSparseDelegateProperty::
        // SerializeItemInternal). UHT fills these for native classes; do the same for dynamic
        // classes. The matching member offset is registered in FinalizeClass once the CDO exists.
        if (NewProperty->IsA<FMulticastSparseDelegateProperty>())
        {
            if (USparseDelegateFunction* SparseSignature = Cast<USparseDelegateFunction>(MulticastDelegateProperty->SignatureFunction))
            {
                if (const UClass* OwningClass = Cast<UClass>(Owner.ToUObject()); OwningClass && SparseSignature->OwningClassName.IsNone())
                {
                    SparseSignature->OwningClassName = OwningClass->GetFName();
                    SparseSignature->DelegateName = NewProperty->GetFName();
                }
            }
        }
    }
    else if (FFieldPathProperty* FieldPathProperty = CastField<FFieldPathProperty>(NewProperty))
    {
        if (PropertyJson->HasTypedField<EJson::String>(TEXT("property_class")))
        {
            FFieldClass* const* PropertyClassPtr = FFieldClass::GetNameToFieldClassMap().Find(TEXT("property_class"));
            // Fall back to FProperty if property class could not be found
            FieldPathProperty->PropertyClass = PropertyClassPtr ? *PropertyClassPtr : FProperty::StaticClass();   
        }
    }
    else
    {
        // TODO: These can be handled together without special casing them by dumping array of FField::GetInnerFields instead of individual fields
        if (FArrayProperty* ArrayProperty = CastField<FArrayProperty>(NewProperty))
        {
            FProperty* Inner = BuildProperty(Context, NewProperty, PropertyJson->GetObjectField(TEXT("inner")));
            ArrayProperty->AddCppProperty(Inner);
        }
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3
        else if (FOptionalProperty* OptionalProperty = CastField<FOptionalProperty>(NewProperty))
        {
            FProperty* ValueProperty = BuildProperty(Context, NewProperty, PropertyJson->GetObjectField(TEXT("inner")));
            OptionalProperty->AddCppProperty(ValueProperty);
        }
#endif
        else if (FSetProperty* SetProperty = CastField<FSetProperty>(NewProperty))
        {
            FProperty* KeyProp = BuildProperty(Context, NewProperty, PropertyJson->GetObjectField(TEXT("key_prop")));
            SetProperty->AddCppProperty(KeyProp);
        }
        else if (FMapProperty* MapProperty = CastField<FMapProperty>(NewProperty))
        {
            FProperty* KeyProp = BuildProperty(Context, NewProperty, PropertyJson->GetObjectField(TEXT("key_prop")));
            FProperty* ValueProp = BuildProperty(Context, NewProperty, PropertyJson->GetObjectField(TEXT("value_prop")));
        
            MapProperty->AddCppProperty(KeyProp);
            MapProperty->AddCppProperty(ValueProp);
        }
    }

    // Access widening: forcefully widen editor-visible properties to blueprint-visible when the type supports it.
    // This ensures as many properties as possible are accessible in blueprints without requiring explicit tagging.
    // Both CPF_Edit and CPF_EditConst properties become blueprint-visible (and writable, see below).
    // Properties already exposed keep their own access: VisibleAnywhere + BlueprintReadWrite stays writable
    if (IsPropertyTypeBlueprintSupported(NewProperty) && !NewProperty->HasAnyPropertyFlags(CPF_BlueprintVisible))
    {
        if (NewProperty->HasAnyPropertyFlags(CPF_Edit | CPF_EditConst))
        {
            NewProperty->PropertyFlags |= CPF_BlueprintVisible;
        }
    }

    // DRG modding: the old UHT stub headers mods were made with dropped BlueprintReadOnly, so mods write to properties the game
    // marks read-only, and the game's VM allows it. Keep every game property writable so those mods still compile
    NewProperty->PropertyFlags &= ~CPF_BlueprintReadOnly;

    return NewProperty;
}

bool FSuziePluginModule::ParseObjectConstructionData(const FDynamicClassGenerationContext& Context, const FString& ObjectPath, FDynamicObjectConstructionData& ObjectConstructionData)
{
    // Retrieve the data for the object
    const TSharedPtr<FJsonObject> ObjectDefinition = Context.GlobalObjectMap->GetObjectField(ObjectPath);
    checkf(ObjectDefinition.IsValid(), TEXT("Failed to find data object by path %s"), *ObjectPath);

    FString OuterObjectPath;
    FString ObjectName;
    ParseObjectPath(ObjectPath, OuterObjectPath, ObjectName);
    ObjectConstructionData.ObjectName = FName(*ObjectName);

    // Find the class of this object
    const FString ObjectClassPath = ObjectDefinition->GetStringField(TEXT("class"));
    ObjectConstructionData.ObjectClass = FindObject<UClass>(nullptr, *ObjectClassPath);
    if (ObjectConstructionData.ObjectClass == nullptr)
    {
        UE_LOG(LogSuzie, Warning, TEXT("Failed to parse data object %s because its class %s was not found"), *ObjectPath, *ObjectClassPath);
        return false;
    }

    // Parse object flags. Flags determine how the object should be created
    static const TArray<TPair<FString, EObjectFlags>> ObjectFlagNameLookup = {
        MakeTuple(FString(TEXT("RF_Public")), RF_Public),
        MakeTuple(FString(TEXT("RF_Standalone")), RF_Standalone),
        MakeTuple(FString(TEXT("RF_Transient")), RF_Transient),
        MakeTuple(FString(TEXT("RF_Transactional")), RF_Transactional),
        MakeTuple(FString(TEXT("RF_ArchetypeObject")), RF_ArchetypeObject),
        MakeTuple(FString(TEXT("RF_ClassDefaultObject")), RF_ClassDefaultObject),
        MakeTuple(FString(TEXT("RF_DefaultSubObject")), RF_DefaultSubObject),
    };

    // Convert struct flag names to the struct flags bitmask
    const TSet<FString> ObjectFlagNames = ParseFlags(ObjectDefinition->GetStringField(TEXT("object_flags")));
    ObjectConstructionData.ObjectFlags = RF_NoFlags;
    for (const auto& [ObjectFlagName, ObjectFlagBitmask] : ObjectFlagNameLookup)
    {
        if (ObjectFlagNames.Contains(ObjectFlagName))
        {
            ObjectConstructionData.ObjectFlags |= ObjectFlagBitmask;
        }
    }
    return true;
}

void FSuziePluginModule::DeserializeEnumValue(const FNumericProperty* UnderlyingProperty, void* PropertyValuePtr, const UEnum* Enum, const TSharedPtr<FJsonValue>& JsonPropertyValue)
{
    if (JsonPropertyValue->Type == EJson::String)
    {
        // If this is a string value, it is a name of the enum constant that we need to parse to an enum value
        int32 EnumIndex = Enum->GetIndexByNameString(JsonPropertyValue->AsString(), EGetByNameFlags::None);

        // Validate that the value was actually valid, and if it was not, reset to the first enum constant
        if (EnumIndex == INDEX_NONE)
        {
            UE_LOG(LogSuzie, Warning, TEXT("Unknown enum constant name %s for enum %s when parsing value of property %s"),
                *JsonPropertyValue->AsString(), *Enum->GetPathName(), *UnderlyingProperty->GetPathName());
            EnumIndex = 0;
        }

        // Retrieve the enum value for the constant index and set it to the property
        const int64 EnumValue = Enum->GetValueByIndex(EnumIndex);
        UnderlyingProperty->SetIntPropertyValue(PropertyValuePtr, EnumValue);
    }
    else
    {
        // If this is a numeric value, it could be a direct enum value as integer, so set it directly without parsing
        int64 EnumValue = (int64)JsonPropertyValue->AsNumber();

        // Validate the value as a valid enum constant and fallback to first enum constant if it is not
        if (!Enum->IsValidEnumValue(EnumValue))
        {
            UE_LOG(LogSuzie, Warning, TEXT("Invalid enum constant value %lld for enum %s when parsing value of property %s"),
                EnumValue, *Enum->GetPathName(), *UnderlyingProperty->GetPathName());
            EnumValue = Enum->GetValueByIndex(0);
        }
        UnderlyingProperty->SetIntPropertyValue(PropertyValuePtr, EnumValue);
    }
}

void FSuziePluginModule::DeserializePropertyValue(const FProperty* Property, void* PropertyValuePtr, const TSharedPtr<FJsonValue>& JsonPropertyValue)
{
    if (const FSoftObjectProperty* SoftObjectProperty = CastField<FSoftObjectProperty>(Property))
    {
        // We do not actually have to load or look for object pointed by soft object properties, we can just set the value as object path instead
        const FSoftObjectPtr SoftObjectPtr(FSoftObjectPath(JsonPropertyValue->AsString()));
        SoftObjectProperty->SetPropertyValue(PropertyValuePtr, SoftObjectPtr);
    }
    else if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property))
    {
        if (!JsonPropertyValue->IsNull())
        {
            // For all other object properties, we must already have the object pointed at in memory, we will not load any objects here
            UObject* Object = StaticFindObject(ObjectProperty->PropertyClass, nullptr, *JsonPropertyValue->AsString());
            ObjectProperty->SetObjectPropertyValue(PropertyValuePtr, Object);
        }
    }
    else if (const FBoolProperty* BoolProperty = CastField<FBoolProperty>(Property))
    {
        // Bool properties need special handling because they are represented as JSON booleans
        BoolProperty->SetPropertyValue(PropertyValuePtr, JsonPropertyValue->AsBool());
    }
    else if (const FNumericProperty* NumericProperty = CastField<FNumericProperty>(Property); NumericProperty && !NumericProperty->IsEnum())
    {
        if (JsonPropertyValue->Type == EJson::Number)
        {
            // If this is a floating point property, just set it to the JSON value
            if (NumericProperty->IsFloatingPoint())
            {
                NumericProperty->SetFloatingPointPropertyValue(PropertyValuePtr, JsonPropertyValue->AsNumber());
            }
            else
            {
                // This is an integer property otherwise. Whenever its signed or unsigned does not matter here,
                // because for really large values they will be saved as text and not double
                NumericProperty->SetIntPropertyValue(PropertyValuePtr, (int64)JsonPropertyValue->AsNumber());
            }
        }
        else
        {
            // This is a string representation of the number, let the numeric property parse it
            NumericProperty->SetNumericPropertyValueFromString(PropertyValuePtr, *JsonPropertyValue->AsString());
        }
    }
    else if (const FNameProperty* NameProperty = CastField<FNameProperty>(Property))
    {
        NameProperty->SetPropertyValue(PropertyValuePtr, FName(*JsonPropertyValue->AsString()));
    }
    else if (const FStrProperty* StrProperty = CastField<FStrProperty>(Property))
    {
        StrProperty->SetPropertyValue(PropertyValuePtr, JsonPropertyValue->AsString());
    }
    else if (const FTextProperty* TextProperty = CastField<FTextProperty>(Property))
    {
        // TODO: Implement once dump format is known
        TextProperty->SetPropertyValue(PropertyValuePtr, FText::AsCultureInvariant(JsonPropertyValue->AsString()));
    }
    else if (const FEnumProperty* EnumProperty = CastField<FEnumProperty>(Property); EnumProperty && EnumProperty->GetEnum())
    {
        DeserializeEnumValue(EnumProperty->GetUnderlyingProperty(), PropertyValuePtr, EnumProperty->GetEnum(), JsonPropertyValue);
    }
    else if (const FByteProperty* ByteProperty = CastField<FByteProperty>(Property); ByteProperty && ByteProperty->Enum)
    {
        // Non enum byte properties are handled above as FNumericProperty case
        DeserializeEnumValue(ByteProperty, PropertyValuePtr, ByteProperty->Enum, JsonPropertyValue);
    }
    else if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property); StructProperty && StructProperty->Struct)
    {
        // Deserialize nested struct properties payload
        DeserializeStructProperties(StructProperty->Struct, PropertyValuePtr, JsonPropertyValue->AsObject());
    }
    else if (const FFieldPathProperty* FieldPathProperty = CastField<FFieldPathProperty>(Property))
    {
        const TFieldPath<FProperty> FieldPath(*JsonPropertyValue->AsString());
        FieldPathProperty->SetPropertyValue(PropertyValuePtr, FieldPath);
    }
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 3
    else if (const FOptionalProperty* OptionalProperty = CastField<FOptionalProperty>(Property))
    {
        // If JSON property value is null, optional property is unset
        if (JsonPropertyValue->Type == EJson::Null)
        {
            OptionalProperty->MarkUnset(PropertyValuePtr);
        }
        else
        {
            // Deserialize the inner property value otherwise
            void* ValuePropertyValuePtr = OptionalProperty->MarkSetAndGetInitializedValuePointerToReplace(PropertyValuePtr);
            DeserializePropertyValue(OptionalProperty->GetValueProperty(), ValuePropertyValuePtr, JsonPropertyValue);
        }
    }
#endif
    else if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
    {
        const TArray<TSharedPtr<FJsonValue>>& ArrayElementJsonValues = JsonPropertyValue->AsArray();
        FScriptArrayHelper ArrayValueHelper(ArrayProperty, PropertyValuePtr);

        ArrayValueHelper.Resize(ArrayElementJsonValues.Num());
        for (int32 ElementIndex = 0; ElementIndex < ArrayElementJsonValues.Num(); ElementIndex++)
        {
            // GetElementPtr does not exist in <5.3 and this one will inline
            // If inlining is undesirable, wrapper or ifdef can be used
            void* ElementValuePtr = ArrayValueHelper.GetRawPtr(ElementIndex);
            DeserializePropertyValue(ArrayProperty->Inner, ElementValuePtr, ArrayElementJsonValues[ElementIndex]);
        }
    }
    else if (const FSetProperty* SetProperty = CastField<FSetProperty>(Property))
    {
        const TArray<TSharedPtr<FJsonValue>>& SetElementJsonValues = JsonPropertyValue->AsArray();
        FScriptSetHelper SetValueHelper(SetProperty, PropertyValuePtr);
        
        for (const TSharedPtr<FJsonValue>& ElementJsonValue : SetElementJsonValues)
        {
            const int32 NewElementIndex = SetValueHelper.AddDefaultValue_Invalid_NeedsRehash();
            void* ElementValuePtr = SetValueHelper.GetElementPtr(NewElementIndex);
            DeserializePropertyValue(SetProperty->ElementProp, ElementValuePtr, ElementJsonValue);
        }
        SetValueHelper.Rehash();
    }
    else if (const FMapProperty* MapProperty = CastField<FMapProperty>(Property))
    {
        const TArray<TSharedPtr<FJsonValue>>& MapPairJsonValues = JsonPropertyValue->AsArray();
        FScriptMapHelper MapValueHelper(MapProperty, PropertyValuePtr);
        
        for (const TSharedPtr<FJsonValue>& ElementJsonValue : MapPairJsonValues)
        {
            const int32 NewPairIndex = MapValueHelper.AddDefaultValue_Invalid_NeedsRehash();
            void* KeyElementPtr = MapValueHelper.GetKeyPtr(NewPairIndex);
            void* ValueElementPtr = MapValueHelper.GetValuePtr(NewPairIndex);

            const TArray<TSharedPtr<FJsonValue>>& PairValue = ElementJsonValue->AsArray();
            if (PairValue.Num() == 2)
            {
                DeserializePropertyValue(MapProperty->KeyProp, KeyElementPtr, PairValue[0]);
                DeserializePropertyValue(MapProperty->ValueProp, ValueElementPtr, PairValue[1]);
            }
        }
        MapValueHelper.Rehash();
    }
}

void FSuziePluginModule::DeserializeStructProperties(const UStruct* Struct, void* StructData, const TSharedPtr<FJsonObject>& PropertyValues)
{
    for (TFieldIterator<FProperty> PropertyIterator(Struct, EFieldIteratorFlags::IncludeSuper, EFieldIteratorFlags::IncludeDeprecated, EFieldIteratorFlags::IncludeInterfaces); PropertyIterator; ++PropertyIterator)
    {
        const FProperty* Property = *PropertyIterator;
        if (!PropertyValues->HasField(Property->GetName())) continue;

        const TSharedPtr<FJsonValue> PropertyJsonValue = PropertyValues->Values.FindChecked(Property->GetName());
        if (Property->ArrayDim != 1)
        {
            // Handle static array properties here to avoid special handling in DeserializePropertyValue
            const TArray<TSharedPtr<FJsonValue>>& StaticArrayPropertyJsonValues = PropertyJsonValue->AsArray();
            for (int32 ArrayIndex = 0; ArrayIndex < FMath::Min(Property->ArrayDim, StaticArrayPropertyJsonValues.Num()); ArrayIndex++)
            {
                void* ElementValuePtr = Property->ContainerPtrToValuePtr<void>(StructData, ArrayIndex);
                const TSharedPtr<FJsonValue> ElementJsonValue = StaticArrayPropertyJsonValues[ArrayIndex];
                DeserializePropertyValue(Property, ElementValuePtr, ElementJsonValue);
            }
        }
        else
        {
            // This is a normal non-static-array property that can be serialized through DeserializePropertyValue
            void* PropertyValuePtr = Property->ContainerPtrToValuePtr<void>(StructData);
            DeserializePropertyValue(Property, PropertyValuePtr, PropertyJsonValue);
        }
    }
}

UClass* FSuziePluginModule::GetNativeParentClassForDynamicClass(const UClass* InDynamicClass)
{
    // Find native parent class for this polymorphic class, skipping any generated class parents
    UClass* NativeParentClass = InDynamicClass ? InDynamicClass->GetSuperClass() : nullptr;
    while (NativeParentClass && NativeParentClass->ClassConstructor == &FSuziePluginModule::PolymorphicClassConstructorInvocationHelper)
    {
        NativeParentClass = NativeParentClass->GetSuperClass();
    }
    return NativeParentClass;
}

UClass* FSuziePluginModule::GetDynamicParentClassForBlueprintClass(UClass* InBlueprintClass)
{
    // Find the polymorphic class we are currently constructing, in case this is a derived blueprint class
    UClass* CurrentClass = InBlueprintClass;
    while (CurrentClass->ClassConstructor == &FSuziePluginModule::PolymorphicClassConstructorInvocationHelper && !DynamicClassConstructionData.Contains(CurrentClass))
    {
        CurrentClass = CurrentClass->GetSuperClass();
    }
    return CurrentClass;
}

// Mirrors layout of first 3 members of FObjectInitializer
struct FObjectInitializerAccessStub
{
    UObject* Obj;
    UObject* ObjectArchetype;
    bool bCopyTransientsFromClassDefaults;
};

// Same as FObjectInitializer::InitProperties for one default subobject and its nested default subobjects.
// ArchetypeToObject maps everything under the archetype to our counterpart (or null) so no reference is left pointing into the archetype
static void CopyDefaultSubobjectValuesFromArchetype(UObject* Subobject, UObject* SubobjectArchetype, const TMap<UObject*, UObject*>& ArchetypeToObject)
{
    for (FProperty* Property = SubobjectArchetype->GetClass()->PropertyLink; Property; Property = Property->PropertyLinkNext)
    {
        if (Property->HasAnyPropertyFlags(CPF_Transient)) continue;

        // Raw value pointers, not the _InContainer accessors, so native setters (e.g. SetWaterMeshOverride) aren't run on the CDO
        if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property); ObjectProperty && Property->ArrayDim == 1)
        {
            UObject* Value = ObjectProperty->GetObjectPropertyValue(ObjectProperty->ContainerPtrToValuePtr<void>(SubobjectArchetype));
            if (UObject* const* Counterpart = Value ? ArchetypeToObject.Find(Value) : nullptr)
            {
                Value = *Counterpart;
            }
            ObjectProperty->SetObjectPropertyValue(ObjectProperty->ContainerPtrToValuePtr<void>(Subobject), Value);
            continue;
        }
        Property->CopyCompleteValue_InContainer(Subobject, SubobjectArchetype);
    }

    // Containers (e.g. a mover component's MovementModes map) were copied as is; point their references at our objects
    #if ENGINE_MAJOR_VERSION >= 5
    FArchiveReplaceObjectRef<UObject> ReplaceArchetypeRefs(Subobject, ArchetypeToObject, EArchiveReplaceObjectFlags::IgnoreOuterRef | EArchiveReplaceObjectFlags::IgnoreArchetypeRef);
#else
    FArchiveReplaceObjectRef<UObject> ReplaceArchetypeRefs(Subobject, ArchetypeToObject, /*bNullPrivateRefs*/ false, /*bIgnoreOuterRef*/ true, /*bIgnoreArchetypeRef*/ true);
#endif

    TArray<UObject*> NestedSubobjects;
    GetObjectsWithOuter(Subobject, NestedSubobjects, false);
    for (UObject* NestedSubobject : NestedSubobjects)
    {
        UObject* NestedArchetype = NestedSubobject->HasAnyFlags(RF_DefaultSubObject) ? SubobjectArchetype->GetDefaultSubobjectByName(NestedSubobject->GetFName()) : nullptr;
        if (NestedArchetype && NestedSubobject->IsA(NestedArchetype->GetClass()))
        {
            CopyDefaultSubobjectValuesFromArchetype(NestedSubobject, NestedArchetype, ArchetypeToObject);
        }
    }
}

void FSuziePluginModule::PolymorphicClassConstructorInvocationHelper(const FObjectInitializer& ObjectInitializer)
{
    const UClass* NativeParentClass = GetNativeParentClassForDynamicClass(ObjectInitializer.GetClass());
    const UClass* TopLevelDynamicClass = GetDynamicParentClassForBlueprintClass(ObjectInitializer.GetClass());

    // We must have valid construction data for all dynamic classes
    const FDynamicClassConstructionData* TopLevelClassConstructionData = DynamicClassConstructionData.Find(TopLevelDynamicClass);
    checkf(TopLevelClassConstructionData, TEXT("Failed to find dynamic class construction data for dynamic class %s"), *TopLevelDynamicClass->GetPathName());

    // Run logic necessary for the top level dynamic class object. That includes setting up defautl subobject overrides and the active archetype to use for property copying
    {
        // If no explicit archetype has been provided for this object construction, or archetype is a CDO of the current class, set it to the default object archetype instead
        // This will ensure that correct property values are copied from the CDO for all object properties and subobjects are created using correct templates and not their CDO values
        // This has to be done before we call the parent constructor and create any default subobjects
        //
        // Only redirect when the object being constructed is exactly the top level dynamic class. 
        // The DefaultObjectArchetype is an instance sized to TopLevelDynamicClass; if the object is a more-derived class
        // FObjectInitializer::InitProperties walks the derived class's property list and copies each property out of this smaller parent-sized archetype. 
        // Properties the subclass adds live past the end of the archetype's allocation, so the engine reads out of bounds - which
        // corrupts non-trivially-constructed values and crashes. 
        // For derived classes we leave the engine's natural archetype (the derived class's own CDO) in place,
        // which is full-sized and already carries the correct inherited + Blueprint-added defaults.
        if ((ObjectInitializer.GetArchetype() == nullptr || ObjectInitializer.GetArchetype() == ObjectInitializer.GetClass()->ClassDefaultObject)
            && TopLevelClassConstructionData->DefaultObjectArchetype
            && TopLevelDynamicClass == ObjectInitializer.GetClass())
        {
            FObjectInitializerAccessStub* ObjectInitializerAccess = reinterpret_cast<FObjectInitializerAccessStub*>(&ObjectInitializer.Get());
            ObjectInitializerAccess->ObjectArchetype = TopLevelClassConstructionData->DefaultObjectArchetype;
            ObjectInitializerAccess->bCopyTransientsFromClassDefaults = true; // we want to copy the transient property values from archetype as well
        }
        
        // Before we execute the class constructor of our parent native class, apply overrides to subobject types that the parent class might create
        for (const FDynamicObjectConstructionData& SubobjectConstructionData : TopLevelClassConstructionData->DefaultSubobjects)
        {
            // ReSharper disable once CppExpressionWithoutSideEffects
            ObjectInitializer.SetDefaultSubobjectClass(SubobjectConstructionData.ObjectName, SubobjectConstructionData.ObjectClass);
        }
        // Disable creation of certain subobjects that this class does not want to have
        for (const FName& DisabledSubobjectName : TopLevelClassConstructionData->SuppressedDefaultSubobjects)
        {
            // ReSharper disable once CppExpressionWithoutSideEffects
            ObjectInitializer.DoNotCreateDefaultSubobject(DisabledSubobjectName);
        }
        
        // Also apply overrides for nested subobject types. These are very rare but should be handled regardless
        // TODO: We do not handle disabled nested default subobjects currently. Case is extremely rare and nested subobjects are extremely rare themselves, so this can be revised later
        for (const FNestedDefaultSubobjectOverrideData& SubobjectOverrideData : TopLevelClassConstructionData->DefaultSubobjectOverrides)
        {
#if ENGINE_MAJOR_VERSION >= 5
            // ReSharper disable once CppExpressionWithoutSideEffects
            ObjectInitializer.SetNestedDefaultSubobjectClass(SubobjectOverrideData.SubobjectPath, SubobjectOverrideData.OverridenClass);
#else
            // UE4's FObjectInitializer can only override top level default subobjects
            UE_LOG(LogSuzie, Verbose, TEXT("Nested default subobject class override for %s is not supported on UE4, skipping"), *SubobjectOverrideData.OverridenClass->GetName());
#endif
        }
    }
    
    // Run the constructor for that parent native class now to get an initialized object of the parent class type and parent default subobjects
    NativeParentClass->ClassConstructor(ObjectInitializer);

    // Gather all dynamic classes that contribute to the object being constructed, starting at the top level one
    TArray<const UClass*, TInlineAllocator<8>> DynamicClassHierarchyTree;
    const UClass* CurrentDynamicClass = TopLevelDynamicClass;
    while (CurrentDynamicClass->ClassConstructor == &FSuziePluginModule::PolymorphicClassConstructorInvocationHelper)
    {
        DynamicClassHierarchyTree.Add(CurrentDynamicClass);
        CurrentDynamicClass = CurrentDynamicClass->GetSuperClass();
    }

    // Run constructors for each dynamic class in reverse order, e.g. from the furthest parent to the top level class
    for (int32 i = DynamicClassHierarchyTree.Num() - 1; i >= 0; i--)
    {
        ExecutePolymorphicClassConstructorFrameForDynamicClass(ObjectInitializer, DynamicClassHierarchyTree[i]);
    }

    // The engine doesn't copy default subobject values from the archetype when constructing a CDO (native constructors set them instead),
    // so a blueprint CDO of a dynamic class gets class defaults (e.g. RootComponent Mobility). Copy them from the dynamic parent CDO's subobjects
    UObject* Object = ObjectInitializer.GetObj();
    UObject* Archetype = ObjectInitializer.GetArchetype();
    if (Object->HasAnyFlags(RF_ClassDefaultObject) && Archetype && Archetype->HasAnyFlags(RF_ClassDefaultObject)
        && DynamicClassConstructionData.Contains(Archetype->GetClass()))
    {
        // Map every object under the archetype (sibling components, nested movement modes, ...) to ours at the same path, or null
        TArray<UObject*> ArchetypeObjects;
        GetObjectsWithOuter(Archetype, ArchetypeObjects, true);
        TMap<UObject*, UObject*> ArchetypeToObject;
        for (UObject* ArchetypeObject : ArchetypeObjects)
        {
            TArray<FName, TInlineAllocator<4>> RelativePath;
            for (const UObject* Current = ArchetypeObject; Current && Current != Archetype; Current = Current->GetOuter())
            {
                RelativePath.Insert(Current->GetFName(), 0);
            }
            UObject* Counterpart = Object;
            for (int32 i = 0; Counterpart && i < RelativePath.Num(); i++)
            {
                Counterpart = StaticFindObjectFast(UObject::StaticClass(), Counterpart, RelativePath[i]);
            }
            ArchetypeToObject.Add(ArchetypeObject, Counterpart);
        }

        // Snapshot first: the hash can't be modified while iterating it
        TArray<UObject*> Subobjects;
        GetObjectsWithOuter(Object, Subobjects, false);
        for (UObject* Subobject : Subobjects)
        {
            if (!Subobject->HasAnyFlags(RF_DefaultSubObject)) continue;

            UObject* SubobjectArchetype = Archetype->GetDefaultSubobjectByName(Subobject->GetFName());
            if (!SubobjectArchetype || !Subobject->IsA(SubobjectArchetype->GetClass())) continue;

            CopyDefaultSubobjectValuesFromArchetype(Subobject, SubobjectArchetype, ArchetypeToObject);
        }
    }
}

void FSuziePluginModule::ExecutePolymorphicClassConstructorFrameForDynamicClass(const FObjectInitializer& ObjectInitializer, const UClass* DynamicClass)
{
    // We must have valid construction data for all dynamic classes
    const FDynamicClassConstructionData* ClassConstructionData = DynamicClassConstructionData.Find(DynamicClass);
    checkf(ClassConstructionData, TEXT("Failed to find dynamic class construction data for dynamic class %s"), *DynamicClass->GetPathName());

    // Run property initializers for properties defined in this class that need constructor calls
    for (const FProperty* Property : ClassConstructionData->PropertiesToConstruct)
    {
        Property->InitializeValue_InContainer(ObjectInitializer.GetObj());
    }
    
    // Create missing default subobjects for this dynamic class type
    for (const FDynamicObjectConstructionData& SubobjectConstructionData : ClassConstructionData->DefaultSubobjects)
    {
        if (StaticFindObjectFast(SubobjectConstructionData.ObjectClass, ObjectInitializer.GetObj(), SubobjectConstructionData.ObjectName) == nullptr)
        {
            ObjectInitializer.CreateDefaultSubobject(ObjectInitializer.GetObj(),
                SubobjectConstructionData.ObjectName, UObject::StaticClass(), SubobjectConstructionData.ObjectClass,
                true, EnumHasAnyFlags(SubobjectConstructionData.ObjectFlags, RF_Transient));
        }
    }

    // Create missing nested default subobjects (e.g. a mover component's movement modes made by the owning actor's native constructor).
    // Entries are in parent-first order, so each one's outer has already been created
    for (const FNestedDefaultSubobjectOverrideData& NestedSubobjectData : ClassConstructionData->DefaultSubobjectOverrides)
    {
        UObject* Outer = ObjectInitializer.GetObj();
        for (int32 i = 0; Outer && i < NestedSubobjectData.SubobjectPath.Num() - 1; i++)
        {
            Outer = StaticFindObjectFast(UObject::StaticClass(), Outer, NestedSubobjectData.SubobjectPath[i]);
        }
        const FName ObjectName = NestedSubobjectData.SubobjectPath.Last();
        if (Outer && StaticFindObjectFast(UObject::StaticClass(), Outer, ObjectName) == nullptr)
        {
            ObjectInitializer.CreateDefaultSubobject(Outer, ObjectName, UObject::StaticClass(), NestedSubobjectData.OverridenClass,
                true, EnumHasAnyFlags(NestedSubobjectData.ObjectFlags, RF_Transient));
        }
    }
}

void FSuziePluginModule::CollectNestedDefaultSubobjectTypeOverrides(FDynamicClassGenerationContext& Context, TArray<FName> SubobjectNameStack, const FString& SubobjectPath, TArray<FNestedDefaultSubobjectOverrideData>& OutSubobjectOverrideData)
{
    const TSharedPtr<FJsonObject> ObjectDefinition = Context.GlobalObjectMap->GetObjectField(SubobjectPath);
    checkf(ObjectDefinition.IsValid(), TEXT("Failed to find subobject object by path %s"), *SubobjectPath);
    
    // Parse construction data for this object first. Skip if this is not a subobject
    FDynamicObjectConstructionData ObjectConstructionData;
    if (!ParseObjectConstructionData(Context, SubobjectPath, ObjectConstructionData) || !EnumHasAnyFlags(ObjectConstructionData.ObjectFlags, RF_DefaultSubObject))
    {
        return;
    }
    // Class of the overriden default subobject might not have been finalized yet, in which case we have to finalize it now to have its archetype with correct values
    if (Context.ClassesPendingFinalization.Contains(ObjectConstructionData.ObjectClass))
    {
        FinalizeClass(Context, ObjectConstructionData.ObjectClass);
    }

    // Add the name of this object to the stack. If this is not a top level subobject, add it to the override list
    SubobjectNameStack.Add(ObjectConstructionData.ObjectName);
    if (SubobjectNameStack.Num() > 1)
    {
        OutSubobjectOverrideData.Add(FNestedDefaultSubobjectOverrideData{SubobjectNameStack, ObjectConstructionData.ObjectClass, ObjectConstructionData.ObjectFlags});
    }

    // Iterate over children and collect nested default subobject overrides for them
    if (ObjectDefinition->HasTypedField<EJson::Array>(TEXT("children")))
    {
        const TArray<TSharedPtr<FJsonValue>>& Children = ObjectDefinition->GetArrayField(TEXT("children"));
        for (const TSharedPtr<FJsonValue>& ChildJsonValue : Children)
        {
            // CollectNestedDefaultSubobjectTypeOverrides will discard children that are not actually subobjects
            const FString ChildPath = ChildJsonValue->AsString();
            CollectNestedDefaultSubobjectTypeOverrides(Context, SubobjectNameStack, ChildPath, OutSubobjectOverrideData);
        }
    }
}

void FSuziePluginModule::DeserializeObjectAndSubobjectPropertyValuesRecursive(const FDynamicClassGenerationContext& Context, UObject* Object, const TSharedPtr<FJsonObject>& ObjectDefinition)
{
    // Deserialize property values for this object first
    if (ObjectDefinition->HasTypedField<EJson::Object>(TEXT("property_values")))
    {
        const TSharedPtr<FJsonObject> PropertyValues = ObjectDefinition->GetObjectField(TEXT("property_values"));
        DeserializeStructProperties(Object->GetClass(), Object, PropertyValues);
    }

    // Iterate over children and deserialize values for the ones that already exist as default subobjects
    if (ObjectDefinition->HasTypedField<EJson::Array>(TEXT("children")))
    {
        const TArray<TSharedPtr<FJsonValue>>& Children = ObjectDefinition->GetArrayField(TEXT("children"));
        for (const TSharedPtr<FJsonValue>& ChildJsonValue : Children)
        {
            const FString ChildPath = ChildJsonValue->AsString();
            
            // Parse object construction data and check if it is a default subobject
            FDynamicObjectConstructionData ObjectConstructionData;
            if (ParseObjectConstructionData(Context, ChildPath, ObjectConstructionData) && EnumHasAnyFlags(ObjectConstructionData.ObjectFlags, RF_DefaultSubObject))
            {
                const TSharedPtr<FJsonObject> SubobjectDefinition = Context.GlobalObjectMap->GetObjectField(ChildPath);
                UObject* SubobjectInstance = StaticFindObjectFast(ObjectConstructionData.ObjectClass, Object, ObjectConstructionData.ObjectName);

                // If we have a constructed subobject instance, deserialize the properties into that instance
                if (SubobjectDefinition && SubobjectInstance && SubobjectInstance->HasAnyFlags(RF_DefaultSubObject))
                {
                    DeserializeObjectAndSubobjectPropertyValuesRecursive(Context, SubobjectInstance, SubobjectDefinition);   
                }
            }
        }
    }
}

void FSuziePluginModule::FinalizeClass(FDynamicClassGenerationContext& Context, UClass* Class)
{
    // Skip this class if it has already been finalized as a dependency of its child class
    if (!Context.ClassesPendingFinalization.Contains(Class))
    {
        return;
    }

    // Find the definition for the class default object
    const FString ClassDefaultObjectPath = Context.ClassesPendingFinalization.FindAndRemoveChecked(Class);

    // Finalize our parent class first since we require parent class CDO to be populated before CDO for this class can be created
    UClass* ParentClass = Class->GetSuperClass();
    if (ParentClass && Context.ClassesPendingFinalization.Contains(ParentClass))
    {
        FinalizeClass(Context, ParentClass);
    }

    const TSharedPtr<FJsonObject> ClassDefaultObjectDefinition = Context.GlobalObjectMap->GetObjectField(ClassDefaultObjectPath);
    checkf(ClassDefaultObjectDefinition.IsValid(), TEXT("Failed to find default object by path %s"), *ClassDefaultObjectPath);

    // Iterate child objects of the class default object to find default subobjects that we want to construct before we deserialize the data
    FDynamicClassConstructionData& ClassConstructionData = DynamicClassConstructionData.FindOrAdd(Class);
    TSet<FName> CreatedDefaultSubobjects;
    
    const TArray<TSharedPtr<FJsonValue>>& Children = ClassDefaultObjectDefinition->GetArrayField(TEXT("children"));
    for (const TSharedPtr<FJsonValue>& ChildObjectPathValue : Children)
    {
        FString ChildPath = ChildObjectPathValue->AsString();
        FDynamicObjectConstructionData ChildObjectConstructionData;
        if (ParseObjectConstructionData(Context, ChildPath, ChildObjectConstructionData) && EnumHasAnyFlags(ChildObjectConstructionData.ObjectFlags, RF_DefaultSubObject))
        {
            // Class of our default subobject might not have been finalized yet, in which case we have to finalize it now to have its archetype with correct values
            if (Context.ClassesPendingFinalization.Contains(ChildObjectConstructionData.ObjectClass))
            {
                FinalizeClass(Context, ChildObjectConstructionData.ObjectClass);
            }
            ClassConstructionData.DefaultSubobjects.Add(ChildObjectConstructionData);
            CreatedDefaultSubobjects.Add(ChildObjectConstructionData.ObjectName);
            
            // Collect subobject overrides for this subobject
            CollectNestedDefaultSubobjectTypeOverrides(Context, TArray<FName>(), ChildPath, ClassConstructionData.DefaultSubobjectOverrides);
        }
    }

    // Iterate default subobjects of our parent native class. If we have not created one of them, it means it has been explicitly disabled
    // TODO: This does not handle disabled nested default subobjects.
    const UClass* NativeParentClass = GetNativeParentClassForDynamicClass(Class);
    ForEachObjectWithOuter(NativeParentClass->GetDefaultObject(), [&](const UObject* ArchetypeDefaultSubobject)
    {
        if (ArchetypeDefaultSubobject->HasAnyFlags(RF_DefaultSubObject) && !CreatedDefaultSubobjects.Contains(ArchetypeDefaultSubobject->GetFName()))
        {
            ClassConstructionData.SuppressedDefaultSubobjects.Add(ArchetypeDefaultSubobject->GetFName());
        }
    }, false);
    
    // Assemble reference token stream for garbage collector
    Class->AssembleReferenceTokenStream(true);
    // Create class default object now that we have class object construction data
    UObject* ClassDefaultObject = Class->GetDefaultObject(true);

    // Register sparse delegate member offsets for this class. UHT-generated code does this for
    // native classes; without it FSparseDelegateStorage::ResolveSparseOwner check-fails when a
    // cooked asset deserializes a bound sparse delegate of a dynamic class.
    for (FField* Field = Class->ChildProperties; Field; Field = Field->Next)
    {
        if (const FMulticastSparseDelegateProperty* SparseDelegateProperty = CastField<FMulticastSparseDelegateProperty>(Field))
        {
            FSparseDelegateStorage::RegisterDelegateOffset(ClassDefaultObject, SparseDelegateProperty->GetFName(), SparseDelegateProperty->GetOffset_ForInternal());
        }
    }

    // Recursively deserialize property values for the default object and its subobjects (and their nested subobjects)
    DeserializeObjectAndSubobjectPropertyValuesRecursive(Context, ClassDefaultObject, ClassDefaultObjectDefinition);

    // Create an archetype by duplicating the CDO. We will use that archetype instead of CDO for priming the instances with correct values
    // Do not create archetypes for NetConnection-derived classes, they have faulty shutdown logic leading to a crash on exit
    // Do not create archetypes for GameInstance-derived classes, EndPlayMap iterates all UGameInstance objects and calls
    // MarkAsGarbage on them which asserts !IsRooted(), but our archetypes are rooted via AddToRoot to prevent GC
    // Do not create archetypes for WaterBody-derived classes: PostDuplicate on UWaterBodyComponent calls UpdateWaterBody->OnUpdateBody
    // which calls RegisterComponent on dynamically-created collision components. RegisterComponent requires a valid world,
    // but the archetype actor is not part of any world, triggering an ensure failure.
    static const UClass* WaterBodyClass = FindObject<UClass>(nullptr, TEXT("/Script/Water.WaterBody"));
    const bool bIsWaterBodyClass = WaterBodyClass && Class->IsChildOf(WaterBodyClass);
    // Do not create archetypes for reflection/asset types (UClass, UScriptStruct, UFunction, UEnum and UBlueprint subclasses, e.g. ScriptPlugin's
    // ScriptBlueprint/ScriptBlueprintGeneratedClass). A duplicated UClass CDO is a headless class with no ClassAddReferencedObjects that GC's token
    // stream assembly asserts on, and a duplicated blueprint gets compiled. Nothing is ever constructed from such an archetype anyway.
    const bool bIsReflectionType = Class->IsChildOf<UField>() || Class->IsChildOf<UBlueprintCore>();
    if (!Class->IsChildOf<UNetConnection>() && !Class->IsChildOf<UGameInstance>() && !bIsWaterBodyClass && !bIsReflectionType)
    {
        const FString ArchetypeObjectName = TEXT("InitializationArchetype__") + Class->GetName();
        {
            FScopedAllowAbstractClassAllocation AllowAbstract;
            ClassConstructionData.DefaultObjectArchetype = DuplicateObject(ClassDefaultObject, ClassDefaultObject->GetOuter(), *ArchetypeObjectName);
        }
        ClassConstructionData.DefaultObjectArchetype->ClearFlags(RF_ClassDefaultObject);
        ClassConstructionData.DefaultObjectArchetype->SetFlags(RF_Public | RF_ArchetypeObject | RF_Transactional);
        ClassConstructionData.DefaultObjectArchetype->AddToRoot();
    }
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FSuziePluginModule, Suzie);
