// Rebuilds a cooked blueprint's structure (components, variables, defaults, interfaces, function and event stubs) onto a new editable blueprint

#include "Blueprint/StructureCopy.h"
#include "MeatloadCompat.h"

#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/Engine.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "Components/ActorComponent.h"
#include "Curves/CurveFloat.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/CurveVector.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_Event.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_FunctionEntry.h"
#include "Engine/ComponentDelegateBinding.h"
#include "Engine/InheritableComponentHandler.h"
#include "Engine/TimelineTemplate.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Kismet2/BlueprintEditorUtils.h"

#include "UObject/Package.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadCopy, Log, All);

namespace UE::Meatload
{
void CopyObjectValues(UObject* Source, UObject* Dest)
{
	if (!Source || !Dest)
	{
		return;
	}

	UEngine::FCopyPropertiesForUnrelatedObjectsParams Params;
	Params.bDoDelta = false;
	Params.bClearReferences = false;
#if MEATLOAD_UE5
	Params.bReplaceInternalReferenceUponRead = true;
#endif
	Params.bNotifyObjectReplacement = false;

	UEngine::CopyPropertiesForUnrelatedObjects(Source, Dest, Params);
}

namespace
{
	USCS_Node* CopySCSNodeRecursive(USCS_Node* SourceNode, USimpleConstructionScript* NewSCS, TSet<FName>& OutVariableNames)
	{
		if (!SourceNode || !SourceNode->ComponentClass)
		{
			return nullptr;
		}

		USCS_Node* NewNode = NewSCS->CreateNode(SourceNode->ComponentClass, SourceNode->GetVariableName());
		if (!NewNode)
		{
			UE_LOG(LogMeatloadCopy, Warning, TEXT("Failed to create SCS node for component '%s'"), *SourceNode->GetVariableName().ToString());
			return nullptr;
		}

		if (SourceNode->ComponentTemplate && NewNode->ComponentTemplate)
		{
			CopyObjectValues(SourceNode->ComponentTemplate, NewNode->ComponentTemplate);
			NewNode->ComponentTemplate->CreationMethod = EComponentCreationMethod::SimpleConstructionScript;
		}

		NewNode->AttachToName = SourceNode->AttachToName;
		NewNode->bIsParentComponentNative = SourceNode->bIsParentComponentNative;
		NewNode->ParentComponentOrVariableName = SourceNode->ParentComponentOrVariableName;
		NewNode->ParentComponentOwnerClassName = SourceNode->ParentComponentOwnerClassName;

		OutVariableNames.Add(NewNode->GetVariableName());

		for (USCS_Node* SourceChild : SourceNode->GetChildNodes())
		{
			if (USCS_Node* NewChild = CopySCSNodeRecursive(SourceChild, NewSCS, OutVariableNames))
			{
				NewNode->AddChildNode(NewChild);
			}
		}

		return NewNode;
	}

	TSet<FName> CopyComponentTree(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		TSet<FName> ComponentVarNames;

		USimpleConstructionScript* SourceSCS = SourceBPGC->SimpleConstructionScript;
		if (!SourceSCS)
		{
			return ComponentVarNames;
		}

		if (!NewBP->SimpleConstructionScript)
		{
			NewBP->SimpleConstructionScript = NewObject<USimpleConstructionScript>(NewBP->GeneratedClass);
			NewBP->SimpleConstructionScript->SetFlags(RF_Transactional);
		}
		USimpleConstructionScript* NewSCS = NewBP->SimpleConstructionScript;

		USCS_Node* NewDefaultRoot = NewSCS->GetDefaultSceneRootNode();
		for (USCS_Node* RootNode : SourceSCS->GetRootNodes())
		{
			// A source root matching the new blueprint's default root reuses it, so the copy keeps the source's name
			if (RootNode && NewDefaultRoot && RootNode->ComponentClass == NewDefaultRoot->ComponentClass
				&& RootNode->GetVariableName() == NewDefaultRoot->GetVariableName())
			{
				if (RootNode->ComponentTemplate && NewDefaultRoot->ComponentTemplate)
				{
					CopyObjectValues(RootNode->ComponentTemplate, NewDefaultRoot->ComponentTemplate);
					NewDefaultRoot->ComponentTemplate->CreationMethod = EComponentCreationMethod::SimpleConstructionScript;
				}
				ComponentVarNames.Add(NewDefaultRoot->GetVariableName());
				for (USCS_Node* SourceChild : RootNode->GetChildNodes())
				{
					if (USCS_Node* NewChild = CopySCSNodeRecursive(SourceChild, NewSCS, ComponentVarNames))
					{
						NewDefaultRoot->AddChildNode(NewChild);
					}
				}
				continue;
			}

			if (USCS_Node* NewRoot = CopySCSNodeRecursive(RootNode, NewSCS, ComponentVarNames))
			{
				NewSCS->AddNode(NewRoot);
			}
		}

		return ComponentVarNames;
	}

	void CopyInterfaces(UBlueprintGeneratedClass* SourceBPGC, UClass* ParentClass, UBlueprint* NewBP)
	{
		for (const FImplementedInterface& Interface : SourceBPGC->Interfaces)
		{
			UClass* InterfaceClass = Interface.Class;
			if (!InterfaceClass)
			{
				continue;
			}
			if (ParentClass->ImplementsInterface(InterfaceClass))
			{
				continue;
			}
			#if MEATLOAD_UE5
			FBlueprintEditorUtils::ImplementNewInterface(NewBP, InterfaceClass->GetClassPathName());
#else
			FBlueprintEditorUtils::ImplementNewInterface(NewBP, InterfaceClass->GetFName());
#endif
		}
	}
		
	void CopyVariables(UBlueprintGeneratedClass* SourceBPGC, const TSet<FName>& SkipNames, UBlueprint* NewBP)
	{
		const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();

		for (TFieldIterator<FProperty> PropIt(SourceBPGC, EFieldIteratorFlags::ExcludeSuper); PropIt; ++PropIt)
		{
			FProperty* Prop = *PropIt;
			const FName PropName = Prop->GetFName();

			if (SkipNames.Contains(PropName))
			{
				continue;
			}
			if (PropName.ToString().StartsWith(TEXT("UberGraphFrame")))
			{
				continue;
			}
			// Dispatchers come from CopyDispatchers; blueprints can't declare single delegate members
			if (Prop->IsA<FMulticastDelegateProperty>() || Prop->IsA<FDelegateProperty>())
			{
				continue;
			}

			FEdGraphPinType PinType;
			if (!K2Schema->ConvertPropertyToPinType(Prop, PinType))
			{
				UE_LOG(LogMeatloadCopy, Warning, TEXT("Skipping variable '%s'. property type could not be converted to a pin."), *PropName.ToString());
				continue;
			}

			if (!FBlueprintEditorUtils::AddMemberVariable(NewBP, PropName, PinType))
			{
				UE_LOG(LogMeatloadCopy, Warning, TEXT("Failed to add member variable '%s'."), *PropName.ToString());
			}
		}
	}
		
	// Timeline templates; returns the timeline component, direction and track variables and functions they generate
	TSet<FName> CopyTimelines(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		TSet<FName> GeneratedNames;
		for (UTimelineTemplate* Source : SourceBPGC->Timelines)
		{
			if (!Source)
			{
				continue;
			}
			GeneratedNames.Add(Source->GetVariableName());
			GeneratedNames.Add(Source->GetDirectionPropertyName());
			GeneratedNames.Add(Source->GetUpdateFunctionName());
			GeneratedNames.Add(Source->GetFinishedFunctionName());

			UTimelineTemplate* New = FBlueprintEditorUtils::AddNewTimeline(NewBP, Source->GetVariableName());
			if (!New)
			{
				UE_LOG(LogMeatloadCopy, Warning, TEXT("Failed to add timeline '%s'."), *Source->GetVariableName().ToString());
				continue;
			}
			New->TimelineLength = Source->TimelineLength;
			New->LengthMode = Source->LengthMode;
			New->bAutoPlay = Source->bAutoPlay;
			New->bLoop = Source->bLoop;
			New->bReplicated = Source->bReplicated;
			New->bIgnoreTimeDilation = Source->bIgnoreTimeDilation;
			New->TimelineTickGroup = Source->TimelineTickGroup;

			// Track names are kept; their property and function names take the new template's guid
			auto CopyTracks = [New, NewBP, &GeneratedNames](const auto& SourceTracks, auto& NewTracks, int32 TrackType, auto CurveMember)
			{
				for (const auto& SourceTrack : SourceTracks)
				{
					auto Track = SourceTrack;
					Track.SetTrackName(SourceTrack.GetTrackName(), New);
					if (!Track.bIsExternalCurve && Track.*CurveMember)
					{
						#if MEATLOAD_UE5
						Track.*CurveMember = DuplicateObject((Track.*CurveMember).Get(), NewBP);
#else
						Track.*CurveMember = DuplicateObject(Track.*CurveMember, NewBP);
#endif
					}
					const int32 Index = NewTracks.Add(Track);
					New->AddDisplayTrack(FTTTrackId(TrackType, Index));
				}
			};
			for (const FTTEventTrack& Track : Source->EventTracks)
			{
				GeneratedNames.Add(Track.GetFunctionName());
			}
			for (const FTTFloatTrack& Track : Source->FloatTracks)
			{
				GeneratedNames.Add(Track.GetPropertyName());
			}
			for (const FTTVectorTrack& Track : Source->VectorTracks)
			{
				GeneratedNames.Add(Track.GetPropertyName());
			}
			for (const FTTLinearColorTrack& Track : Source->LinearColorTracks)
			{
				GeneratedNames.Add(Track.GetPropertyName());
			}
			CopyTracks(Source->EventTracks, New->EventTracks, FTTTrackBase::TT_Event, &FTTEventTrack::CurveKeys);
			CopyTracks(Source->FloatTracks, New->FloatTracks, FTTTrackBase::TT_FloatInterp, &FTTFloatTrack::CurveFloat);
			CopyTracks(Source->VectorTracks, New->VectorTracks, FTTTrackBase::TT_VectorInterp, &FTTVectorTrack::CurveVector);
			CopyTracks(Source->LinearColorTracks, New->LinearColorTracks, FTTTrackBase::TT_LinearColorInterp, &FTTLinearColorTrack::CurveLinearColor);
		}
		return GeneratedNames;
	}

	// Event dispatchers: a delegate member plus its signature graph
	TSet<FName> CopyDispatchers(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		TSet<FName> Names;
		const UEdGraphSchema_K2* K2Schema = GetDefault<UEdGraphSchema_K2>();
		for (TFieldIterator<FMulticastDelegateProperty> PropIt(SourceBPGC, EFieldIteratorFlags::ExcludeSuper); PropIt; ++PropIt)
		{
			const FName Name = PropIt->GetFName();
			Names.Add(Name);
			FEdGraphPinType DelegateType;
			DelegateType.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
			if (!FBlueprintEditorUtils::AddMemberVariable(NewBP, Name, DelegateType))
			{
				UE_LOG(LogMeatloadCopy, Warning, TEXT("Failed to add event dispatcher '%s'."), *Name.ToString());
				continue;
			}
			UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(NewBP, Name, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
			Graph->bEditable = false;
			K2Schema->CreateDefaultNodesForGraph(*Graph);
			K2Schema->CreateFunctionGraphTerminators(*Graph, (UClass*)nullptr);
			K2Schema->AddExtraFunctionFlags(Graph, FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Public);
			K2Schema->MarkFunctionEntryAsEditable(Graph, true);
			if (PropIt->SignatureFunction)
			{
				for (UEdGraphNode* Node : Graph->Nodes)
				{
					if (UK2Node_FunctionEntry* Entry = Cast<UK2Node_FunctionEntry>(Node))
					{
						Entry->CreateUserDefinedPinsForFunctionEntryExit(PropIt->SignatureFunction, /*bForFunctionEntry*/true);
					}
				}
			}
			NewBP->DelegateSignatureGraphs.Add(Graph);
		}
		return Names;
	}

	// Events bound to component (or widget) delegates; needs the component variables in the skeleton class
	void CopyComponentBoundEvents(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(NewBP);
		if (!EventGraph)
		{
			return;
		}
		bool bCompiled = false;
		int32 PosY = 0;
		for (const UEdGraphNode* Node : EventGraph->Nodes)
		{
			PosY = FMath::Max(PosY, Node->NodePosY + 256);
		}
		for (const UDynamicBlueprintBinding* Binding : SourceBPGC->DynamicBindingObjects)
		{
			const UComponentDelegateBinding* ComponentBinding = Cast<UComponentDelegateBinding>(Binding);
			if (!ComponentBinding)
			{
				continue;
			}
			for (const FBlueprintComponentDelegateBinding& Entry : ComponentBinding->ComponentDelegateBindings)
			{
				if (!bCompiled)
				{
					FKismetEditorUtilities::CompileBlueprint(NewBP, EBlueprintCompileOptions::RegenerateSkeletonOnly | EBlueprintCompileOptions::SkipGarbageCollection);
					bCompiled = true;
				}
				const FObjectProperty* ComponentProperty = NewBP->SkeletonGeneratedClass
					? FindFProperty<FObjectProperty>(NewBP->SkeletonGeneratedClass, Entry.ComponentPropertyName) : nullptr;
				const FMulticastDelegateProperty* DelegateProperty = ComponentProperty
					? FindFProperty<FMulticastDelegateProperty>(ComponentProperty->PropertyClass, Entry.DelegatePropertyName) : nullptr;
				if (!DelegateProperty)
				{
					UE_LOG(LogMeatloadCopy, Warning, TEXT("Skipping bound event %s.%s: component or delegate not found."),
						*Entry.ComponentPropertyName.ToString(), *Entry.DelegatePropertyName.ToString());
					continue;
				}
				if (FKismetEditorUtilities::FindBoundEventForComponent(NewBP, Entry.DelegatePropertyName, Entry.ComponentPropertyName))
				{
					continue;
				}
				UK2Node_ComponentBoundEvent* EventNode = NewObject<UK2Node_ComponentBoundEvent>(EventGraph);
				EventNode->InitializeComponentBoundEventParams(ComponentProperty, DelegateProperty);
				EventNode->CreateNewGuid();
				EventNode->SetFlags(RF_Transactional);
				EventNode->AllocateDefaultPins();
				EventNode->PostPlacedNewNode();
				EventNode->NodePosY = PosY;
				PosY += 256;
				EventGraph->AddNode(EventNode, /*bFromUI*/false, /*bSelectNewNode*/false);
			}
		}
	}

	bool IsGeneratedFunctionName(const FString& Name)
	{
		return Name.EndsWith(TEXT("__DelegateSignature"))
			|| Name.StartsWith(UEdGraphSchema_K2::FN_ExecuteUbergraphBase.ToString())
			|| Name.StartsWith(TEXT("SequenceEvent__ENTRYPOINT"))
			|| Name.StartsWith(TEXT("BndEvt__"))
			|| Name.StartsWith(TEXT("InpActEvt_"));
	}

	// Required to tell apart events from funcitons. Events compiles to a thunk UFunction whose bytecode calls ExecuteUbergraph_BP
	// Function flags cannot tell them apart as they both use FUNC_BlueprintCallable|FUNC_BlueprintEvent|FUNC_Public
	// manually check if the function is calling into the ubergraph by reading into the script data here
	bool FunctionCallsIntoUbergraph(const UFunction* Func, const UFunction* UberFunc)
	{
		if (!Func || !UberFunc)
		{
			return false;
		}
		const TArray<uint8>& Script = Func->Script;
		const int32 PtrSize = (int32)sizeof(void*);
		if (Script.Num() < PtrSize)
		{
			return false;
		}
		const UFunction* Target = UberFunc;
		const uint8* TargetBytes = reinterpret_cast<const uint8*>(&Target);
		const uint8* Data = Script.GetData();
		for (int32 i = 0; i + PtrSize <= Script.Num(); ++i)
		{
			if (FMemory::Memcmp(Data + i, TargetBytes, PtrSize) == 0)
			{
				return true;
			}
		}
		return false;
	}
	
	UFunction* FindOverriddenFunction(UBlueprint* NewBP, FName FunctionName)
	{
		if (UFunction* InterfaceFunc = FBlueprintEditorUtils::GetInterfaceFunction(NewBP, FunctionName))
		{
			return InterfaceFunc;
		}
		if (NewBP->ParentClass)
		{
			return NewBP->ParentClass->FindFunctionByName(FunctionName);
		}
		return nullptr;
	}

	// Purity, constness, access and net flags of a user function; libraries add their world context parameter themselves
	void CopyFunctionEntryFlags(const UFunction* Func, UBlueprint* NewBP, UEdGraph* Graph)
	{
		for (UEdGraphNode* Node : Graph->Nodes)
		{
			UK2Node_FunctionEntry* Entry = Cast<UK2Node_FunctionEntry>(Node);
			if (!Entry)
			{
				continue;
			}
			const int32 Copied = FUNC_BlueprintPure | FUNC_Const | FUNC_AccessSpecifiers | FUNC_NetFuncFlags | FUNC_Exec;
			Entry->SetExtraFlags((Entry->GetExtraFlags() & ~FUNC_AccessSpecifiers) | (Func->FunctionFlags & Copied));
			if (NewBP->BlueprintType == BPTYPE_FunctionLibrary)
			{
				// The signature pin may have been renamed (__WorldContext1) to avoid the entry's own pin
				TArray<FName> WorldContextPins;
				for (const TSharedPtr<FUserPinInfo>& PinInfo : Entry->UserDefinedPins)
				{
					if (PinInfo.IsValid() && PinInfo->PinName.ToString().StartsWith(TEXT("__WorldContext")))
					{
						WorldContextPins.Add(PinInfo->PinName);
					}
				}
				for (const FName PinName : WorldContextPins)
				{
					Entry->RemoveUserDefinedPinByName(PinName);
				}
				// The entry's own world context pin goes after the parameters
				Entry->ReconstructNode();
			}
		}
	}

	// Overrides of components inherited from a parent blueprint; the keys point at the parent's construction script, which the copy shares
	void CopyInheritedComponentOverrides(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		UInheritableComponentHandler* SourceHandler = SourceBPGC->GetInheritableComponentHandler();
		if (!SourceHandler)
		{
			return;
		}
		TArray<UActorComponent*> Templates;
		SourceHandler->GetAllTemplates(Templates);
		for (UActorComponent* SourceTemplate : Templates)
		{
			const FName VariableName = SourceHandler->FindKey(SourceTemplate).GetSCSVariableName();
			USCS_Node* InheritedNode = nullptr;
			for (UClass* Class = NewBP->ParentClass; Class && !InheritedNode; Class = Class->GetSuperClass())
			{
				UBlueprintGeneratedClass* ParentBPGC = Cast<UBlueprintGeneratedClass>(Class);
				InheritedNode = ParentBPGC && ParentBPGC->SimpleConstructionScript ? ParentBPGC->SimpleConstructionScript->FindSCSNode(VariableName) : nullptr;
			}
			UInheritableComponentHandler* Handler = InheritedNode ? NewBP->GetInheritableComponentHandler(true) : nullptr;
			UActorComponent* NewTemplate = Handler ? Handler->CreateOverridenComponentTemplate(FComponentKey(InheritedNode)) : nullptr;
			if (!NewTemplate)
			{
				UE_LOG(LogMeatloadCopy, Warning, TEXT("Failed to override inherited component '%s'."), *VariableName.ToString());
				continue;
			}
			UEngine::CopyPropertiesForUnrelatedObjects(SourceTemplate, NewTemplate);
		}
	}

	// Templates of Add Component nodes, which the nodes find by name
	void CopyAddComponentTemplates(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP)
	{
		if (!NewBP->GeneratedClass)
		{
			return;
		}
		for (UActorComponent* SourceTemplate : SourceBPGC->ComponentTemplates)
		{
			if (SourceTemplate && !NewBP->FindTemplateByName(SourceTemplate->GetFName()))
			{
				UActorComponent* NewTemplate = NewObject<UActorComponent>(NewBP->GeneratedClass, SourceTemplate->GetClass(), SourceTemplate->GetFName(), RF_ArchetypeObject | RF_Public | RF_Transactional);
				UEngine::CopyPropertiesForUnrelatedObjects(SourceTemplate, NewTemplate);
				NewBP->ComponentTemplates.Add(NewTemplate);
			}
		}
	}

	// Recreate function/event signatures as empty stubs
	void CopyFunctionStubs(UBlueprintGeneratedClass* SourceBPGC, UBlueprint* NewBP, const TSet<FName>& SkipNames)
	{
		UFunction* UberFunc = SourceBPGC->UberGraphFunction;
		UEdGraph* EventGraph = FBlueprintEditorUtils::FindEventGraph(NewBP);

		// Start stub event nodes 5 grid squares below the default event nodes (BeginPlay/Tick/etc)
		const int32 GridSnapSize = 16;
		int32 CurEventY = 0;
		if (EventGraph)
		{
			for (const UEdGraphNode* ExistingNode : EventGraph->Nodes)
			{
				CurEventY = FMath::Max(CurEventY, ExistingNode->NodePosY + FMath::Max(ExistingNode->NodeHeight, 128));
			}
			CurEventY += 5 * GridSnapSize;
		}

		for (TFieldIterator<UFunction> FuncIt(SourceBPGC, EFieldIteratorFlags::ExcludeSuper); FuncIt; ++FuncIt)
		{
			UFunction* Func = *FuncIt;
			const FName FuncName = Func->GetFName();

			// Skip compiler internal / generated / non authored functions
			if (Func == UberFunc || Func->HasAnyFunctionFlags(FUNC_Delegate))
			{
				continue;
			}
			if (IsGeneratedFunctionName(FuncName.ToString()) || SkipNames.Contains(FuncName))
			{
				continue;
			}
			if (FuncName == UEdGraphSchema_K2::FN_UserConstructionScript)
			{
				continue; // The default BP already has a construction script graph
			}

			const bool bIsEvent = FunctionCallsIntoUbergraph(Func, UberFunc);
			UFunction* OverriddenFunc = FindOverriddenFunction(NewBP, FuncName);

			if (bIsEvent && EventGraph)
			{
				if (OverriddenFunc && UEdGraphSchema_K2::FunctionCanBePlacedAsEvent(OverriddenFunc))
				{
					// Event nodes reference the class that first declares the function, also when a parent blueprint overrides it
					UFunction* DeclaringFunc = OverriddenFunc;
					while (UFunction* SuperFunc = DeclaringFunc->GetSuperFunction())
					{
						DeclaringFunc = SuperFunc;
					}
					UClass* OwnerClass = DeclaringFunc->GetOwnerClass()->GetAuthoritativeClass();

					if (UK2Node_Event* Existing = FBlueprintEditorUtils::FindOverrideForFunction(NewBP, OwnerClass, FuncName))
					{
						if (Existing->IsAutomaticallyPlacedGhostNode())
						{
							Existing->SetEnabledState(ENodeEnabledState::Enabled, true);
							Existing->bCommentBubblePinned = false;
							Existing->bCommentBubbleVisible = false;
							Existing->NodeComment.Empty();
						}
						continue; // already present, don't duplicate
					}

					UK2Node_Event* EventNode = NewObject<UK2Node_Event>(EventGraph);
					EventNode->EventReference.SetExternalMember(FuncName, OwnerClass);
					EventNode->bOverrideFunction = true;
					EventNode->CreateNewGuid();
					EventNode->PostPlacedNewNode();
					EventNode->SetFlags(RF_Transactional);
					EventNode->AllocateDefaultPins();
					EventNode->NodePosX = 0;
					EventNode->NodePosY = CurEventY;
					EventGraph->AddNode(EventNode, /*bFromUI*/false, /*bSelectNewNode*/false);
					CurEventY += EventNode->NodeHeight + 256;
				}
				else
				{
					// A blueprint custom event
					UK2Node_CustomEvent::CreateFromFunction(FVector2D(0.0f, (float)CurEventY), EventGraph, FuncName.ToString(), Func, /*bSelectNewNode*/false);
					CurEventY += 256;
				}
				continue;
			}
			
			if (FindObject<UEdGraph>(NewBP, *FuncName.ToString()))
			{
				continue;
			}
			UEdGraph* NewGraph = FBlueprintEditorUtils::CreateNewGraph(NewBP, FuncName, UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());

			if (OverriddenFunc)
			{
				UClass* OverrideClass = FBlueprintEditorUtils::GetOverrideFunctionClass(NewBP, FuncName);
				if (!OverrideClass)
				{
					OverrideClass = OverriddenFunc->GetOwnerClass()->GetAuthoritativeClass();
				}
				FBlueprintEditorUtils::AddFunctionGraph<UClass>(NewBP, NewGraph, /*bIsUserCreated*/false, OverrideClass);
			}
			else
			{
				FBlueprintEditorUtils::AddFunctionGraph<UFunction>(NewBP, NewGraph, /*bIsUserCreated*/true, Func);
				CopyFunctionEntryFlags(Func, NewBP, NewGraph);
			}
		}
	}

} // anonymous namespace

void ReconstructStructure(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP, const FReconstructOptions& Options)
{
	if (!SourceClass || !NewBP || !NewBP->ParentClass)
	{
		return;
	}

	CopyInterfaces(SourceClass, NewBP->ParentClass, NewBP);

	TSet<FName> SkipNames = Options.SkipVariableNames;
	if (Options.bReconstructComponentTree)
	{
		SkipNames.Append(CopyComponentTree(SourceClass, NewBP));
		CopyInheritedComponentOverrides(SourceClass, NewBP);
		CopyAddComponentTemplates(SourceClass, NewBP);
	}

	const TSet<FName> TimelineNames = CopyTimelines(SourceClass, NewBP);
	SkipNames.Append(TimelineNames);
	SkipNames.Append(CopyDispatchers(SourceClass, NewBP));

	CopyVariables(SourceClass, SkipNames, NewBP);
	CopyFunctionStubs(SourceClass, NewBP, TimelineNames);
	CopyComponentBoundEvents(SourceClass, NewBP);

	if (Options.bRebuildGraphs)
	{
		RebuildGraphsOfCopy(SourceClass, NewBP);
	}
}

void CompileAndCopyDefaults(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP)
{
	if (!SourceClass || !NewBP)
	{
		return;
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(NewBP);
	// The copy isn't finished yet, so the editor's save on compile must not save it (saving also spawns it for a thumbnail)
	FKismetEditorUtilities::CompileBlueprint(NewBP, EBlueprintCompileOptions::SkipSave);

	if (UObject* SourceCDO = SourceClass->GetDefaultObject(false))
	{
		if (NewBP->GeneratedClass)
		{
			if (UObject* NewCDO = NewBP->GeneratedClass->GetDefaultObject(false))
			{
				CopyObjectValues(SourceCDO, NewCDO);
			}
		}
	}

	FBlueprintEditorUtils::MarkBlueprintAsModified(NewBP);
}
} // namespace UE::Meatload
