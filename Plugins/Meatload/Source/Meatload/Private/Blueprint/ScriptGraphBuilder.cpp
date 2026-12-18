// Rebuilds K2 graph bodies from cooked blueprint bytecode

#include "Blueprint/ScriptGraphBuilder.h"

#include "MeatloadCompat.h"
#if MEATLOAD_UE5
#include "BlueprintTypePromotion.h"
#endif
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/ComponentDelegateBinding.h"
#include "Engine/LatentActionManager.h"
#include "Engine/TimelineTemplate.h"
#include "Blueprint/GraphLayout.h"
#include "Blueprint/ExpandedNodes.h"
#include "K2Node_AddDelegate.h"
#include "K2Node_BaseMCDelegate.h"
#include "K2Node_AssignmentStatement.h"
#include "K2Node_BreakStruct.h"
#include "K2Node_CallArrayFunction.h"
#include "K2Node_CallDataTableFunction.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallParentFunction.h"
#include "K2Node_CallDelegate.h"
#include "K2Node_CallMaterialParameterCollectionFunction.h"
#include "K2Node_ClearDelegate.h"
#include "K2Node_CommutativeAssociativeBinaryOperator.h"
#include "K2Node_ClassDynamicCast.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Event.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_GetArrayItem.h"
#include "K2Node_GetClassDefaults.h"
#include "K2Node_IfThenElse.h"
#include "K2Node_MakeArray.h"
#include "K2Node_LoadAsset.h"
#include "K2Node_MakeStruct.h"
#include "K2Node_AsyncAction.h"
#include "K2Node_MultiGate.h"
#include "Kismet/BlueprintAsyncActionBase.h"
#include "Kismet/KismetSystemLibrary.h"
#include "K2Node_Message.h"
#if MEATLOAD_UE5
#include "K2Node_PromotableOperator.h"
#endif
#include "K2Node_RemoveDelegate.h"
#include "K2Node_Select.h"
#include "K2Node_Self.h"
#include "K2Node_SwitchEnum.h"
#include "K2Node_SwitchInteger.h"
#include "K2Node_SwitchName.h"
#include "K2Node_SwitchString.h"
#include "K2Node_TemporaryVariable.h"
#include "K2Node_Timeline.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Engine/DynamicBlueprintBinding.h"
#include "Blueprint/KismetBytecode.h"
#include "Blueprint/MacroPatterns.h"
#include "UObject/TextProperty.h"
#include "UObject/UnrealType.h"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadGraph, Log, All);

namespace UE::Meatload
{
static const TCHAR* CustomStructureParamsSection = TEXT("BlueprintReconstruction.CustomStructureParams");

// Functions loaded from reflection data have no metadata beyond what was tagged on load; editor-built ones keep theirs
static bool HasLostMetadata(const UFunction* Function)
{
	return !Function->HasMetaData(TEXT("Category")) && !Function->HasMetaData(TEXT("ToolTip")) && !Function->HasMetaData(FBlueprintMetadata::MD_ArrayParam)
		&& !Function->HasMetaData(FBlueprintMetadata::MD_ArrayDependentParam) && !Function->HasMetaData(FBlueprintMetadata::MD_SetParam)
		&& !Function->HasMetaData(FBlueprintMetadata::MD_MapParam) && !Function->HasMetaData(FBlueprintMetadata::MD_CustomStructureParam);
}

void ApplyStoredCustomStructureParams()
{
	TArray<FString> Entries;
	GConfig->GetArray(CustomStructureParamsSection, TEXT("Functions"), Entries, GEditorPerProjectIni);
	for (const FString& Entry : Entries)
	{
		FString Path;
		FString Params;
		UFunction* Function = Entry.Split(TEXT("|"), &Path, &Params) ? FindObject<UFunction>(nullptr, *Path) : nullptr;
		if (Function && HasLostMetadata(Function))
		{
			Function->SetMetaData(FBlueprintMetadata::MD_CustomStructureParam, *Params);
		}
	}
}

namespace
{
	// Cooked functions lose their metadata; a struct passed to a placeholder int parameter marks it CustomStructureParam.
	// Remembered in the editor config, so the pins stay wildcards after a restart
	void RestoreCustomStructureParams(UFunction* Function, const TArray<FString>& Params)
	{
		const FString Joined = FString::Join(Params, TEXT(","));
		Function->SetMetaData(FBlueprintMetadata::MD_CustomStructureParam, *Joined);
		TArray<FString> Entries;
		GConfig->GetArray(CustomStructureParamsSection, TEXT("Functions"), Entries, GEditorPerProjectIni);
		const FString Prefix = Function->GetPathName() + TEXT("|");
		Entries.RemoveAll([&Prefix](const FString& Entry) { return Entry.StartsWith(Prefix); });
		Entries.Add(Prefix + Joined);
		GConfig->SetArray(CustomStructureParamsSection, TEXT("Functions"), Entries, GEditorPerProjectIni);
		GConfig->Flush(false, GEditorPerProjectIni);
	}

	enum class EVarKind
	{
		Member,
		Param,
		OutParam,
		EventParam,
		TempVar,
		NodeTemp,
		UserLocal,
		Unknown,
	};

	bool IsLetToken(EExprToken Token)
	{
		switch (Token)
		{
		case EX_Let:
		case EX_LetObj:
		case EX_LetBool:
		case EX_LetWeakObjPtr:
		case EX_LetDelegate:
		case EX_LetMulticastDelegate:
			return true;
		default:
			return false;
		}
	}

	bool IsNoOp(EExprToken Token)
	{
		switch (Token)
		{
		case EX_Nothing:
		case EX_NothingInt32:
		case EX_Tracepoint:
		case EX_WireTracepoint:
		case EX_Breakpoint:
		case EX_InstrumentationEvent:
			return true;
		default:
			return false;
		}
	}

	// Drops conversions that K2 pins perform implicitly
	const FKExprPtr& StripImplicit(const FKExprPtr& Expr)
	{
		const FKExprPtr* Current = &Expr;
		while (Current->IsValid())
		{
			const FKExpr& E = **Current;
			const bool bImplicitCast = E.Token == EX_Cast
				&& (E.Byte == CST_DoubleToFloat || E.Byte == CST_FloatToDouble || E.Byte == CST_ObjectToInterface);
			const bool bInterface = E.Token == EX_InterfaceContext || E.Token == EX_ObjToInterfaceCast
				|| E.Token == EX_CrossInterfaceCast || E.Token == EX_InterfaceToObjCast;
			if ((bImplicitCast || bInterface) && E.Children.Num() == 1)
			{
				Current = &E.Children[0];
				continue;
			}
			break;
		}
		return *Current;
	}

	bool IsControlFlow(EExprToken Token)
	{
		switch (Token)
		{
		case EX_Jump:
		case EX_JumpIfNot:
		case EX_Return:
		case EX_EndOfScript:
		case EX_PushExecutionFlow:
		case EX_PopExecutionFlow:
		case EX_PopExecutionFlowIfNot:
		case EX_ComputedJump:
			return true;
		default:
			return false;
		}
	}

	int32 CountReads(const FKExpr& Expr, FName Name)
	{
		int32 Count = Expr.IsVariable() && Expr.GetVariableName() == Name ? 1 : 0;
		for (const FKExprPtr& Child : Expr.Children)
		{
			Count += Child ? CountReads(*Child, Name) : 0;
		}
		return Count;
	}

	// Enum behind a byte or enum property
	UEnum* GetPropertyEnum(const FProperty* Prop)
	{
		if (const FByteProperty* ByteProp = CastField<FByteProperty>(Prop))
		{
			return ByteProp->Enum;
		}
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			return EnumProp->GetEnum();
		}
		return nullptr;
	}

	// Parameters an unconnected pin fills with self: world context and DefaultToSelf
	bool IsSelfDefaultParam(const UFunction* Function, const FProperty* Param)
	{
		const FString Name = Param->GetName();
		return Name == TEXT("__WorldContext") || Function->GetMetaData(FBlueprintMetadata::MD_WorldContext) == Name
			|| Function->GetMetaData(FBlueprintMetadata::MD_DefaultToSelf) == Name;
	}

	FName GetCallName(const FKExpr& Call)
	{
		return Call.Object ? Call.Object->GetFName() : Call.Name;
	}

	int64 GetLiteralInt(const FKExpr& Literal)
	{
		switch (Literal.Token)
		{
		case EX_IntZero:
			return 0;
		case EX_IntOne:
			return 1;
		default:
			return Literal.Int;
		}
	}

	// Bound component events are matched through the class's delegate bindings, their stub names differ in the copy
	UK2Node_Event* FindBoundEvent(const UBlueprintGeneratedClass* SourceClass, const UBlueprint* NewBP, FName FunctionName)
	{
		for (const UDynamicBlueprintBinding* Binding : SourceClass->DynamicBindingObjects)
		{
			const UComponentDelegateBinding* ComponentBinding = Cast<UComponentDelegateBinding>(Binding);
			for (const FBlueprintComponentDelegateBinding& Entry : ComponentBinding ? ComponentBinding->ComponentDelegateBindings : TArray<FBlueprintComponentDelegateBinding>())
			{
				if (Entry.FunctionNameToBind == FunctionName)
				{
					return const_cast<UK2Node_ComponentBoundEvent*>(
						FKismetEditorUtilities::FindBoundEventForComponent(NewBP, Entry.DelegatePropertyName, Entry.ComponentPropertyName));
				}
			}
		}
		return nullptr;
	}

	bool ShouldSkipStructLiteralMember(const FProperty* Prop)
	{
		return Prop->HasAnyPropertyFlags(CPF_Transient | CPF_EditorOnly);
	}

	FText MakeTextLiteral(const FKExpr& Expr)
	{
		switch (Expr.TextType)
		{
		case EBlueprintTextLiteralType::LocalizedText:
#if MEATLOAD_UE5
			return FText::AsLocalizable_Advanced(*Expr.TextNamespace, *Expr.TextKey, Expr.String);
#else
			return FInternationalization::ForUseOnlyByLocMacroAndGraphNodeTextLiterals_CreateText(*Expr.String, *Expr.TextNamespace, *Expr.TextKey);
#endif
		case EBlueprintTextLiteralType::InvariantText:
			return FText::AsCultureInvariant(Expr.String);
		case EBlueprintTextLiteralType::LiteralString:
			return FText::FromString(Expr.String);
		case EBlueprintTextLiteralType::StringTableEntry:
			return FText::FromStringTable(FName(*Expr.TextNamespace), Expr.TextKey);
		default:
			return FText::GetEmpty();
		}
	}

	// Writes a literal expression into a value of Prop at Dest
	bool EvaluateLiteral(const FProperty* Prop, const FKExprPtr& InExpr, void* Dest)
	{
		const FKExprPtr& ExprPtr = StripImplicit(InExpr);
		if (!ExprPtr)
		{
			return false;
		}
		const FKExpr& Expr = *ExprPtr;
		if (Expr.Token == EX_Nothing)
		{
			return true;
		}
		const bool bFloatToken = Expr.Token == EX_FloatConst || Expr.Token == EX_DoubleConst;

		if (const FBoolProperty* BoolProp = CastField<FBoolProperty>(Prop))
		{
			BoolProp->SetPropertyValue(Dest, Expr.Int != 0);
			return true;
		}
		if (const FEnumProperty* EnumProp = CastField<FEnumProperty>(Prop))
		{
			EnumProp->GetUnderlyingProperty()->SetIntPropertyValue(Dest, Expr.Int);
			return true;
		}
		if (const FNumericProperty* NumericProp = CastField<FNumericProperty>(Prop))
		{
			if (NumericProp->IsFloatingPoint())
			{
				NumericProp->SetFloatingPointPropertyValue(Dest, bFloatToken ? Expr.Double : (double)Expr.Int);
			}
			else
			{
				NumericProp->SetIntPropertyValue(Dest, bFloatToken ? (int64)Expr.Double : Expr.Int);
			}
			return true;
		}
		if (CastField<FStrProperty>(Prop))
		{
			*(FString*)Dest = Expr.Token == EX_NameConst ? Expr.Name.ToString() : Expr.String;
			return true;
		}
		if (CastField<FNameProperty>(Prop))
		{
			*(FName*)Dest = Expr.Token == EX_NameConst ? Expr.Name : FName(*Expr.String);
			return true;
		}
		if (CastField<FTextProperty>(Prop))
		{
			*(FText*)Dest = Expr.Token == EX_TextConst ? MakeTextLiteral(Expr) : FText::FromString(Expr.String);
			return true;
		}
		if (const FSoftObjectProperty* SoftProp = CastField<FSoftObjectProperty>(Prop))
		{
			if (Expr.Token == EX_SoftObjectConst && Expr.Children.Num() == 1)
			{
				*(FSoftObjectPtr*)Dest = FSoftObjectPath(Expr.Children[0]->String);
				return true;
			}
			if (Expr.Token == EX_ObjectConst || Expr.Token == EX_NoObject)
			{
				SoftProp->SetObjectPropertyValue(Dest, Expr.Object);
				return true;
			}
			return false;
		}
		if (const FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
		{
			if (Expr.Token == EX_ObjectConst || Expr.Token == EX_NoObject)
			{
				ObjectProp->SetObjectPropertyValue(Dest, Expr.Object);
				return true;
			}
			return false;
		}
		if (CastField<FInterfaceProperty>(Prop))
		{
			return Expr.Token == EX_NoInterface || Expr.Token == EX_NoObject;
		}
		if (const FStructProperty* StructProp = CastField<FStructProperty>(Prop))
		{
			UScriptStruct* Struct = StructProp->Struct;
			if (Expr.Token == EX_VectorConst && Struct == TBaseStructure<FVector>::Get())
			{
				*(FVector*)Dest = Expr.Vector;
				return true;
			}
#if MEATLOAD_UE5
			if (Expr.Token == EX_Vector3fConst && Struct == TVariantStructure<FVector3f>::Get())
			{
				*(FVector3f*)Dest = FVector3f(Expr.Vector);
				return true;
			}
#endif
			if (Expr.Token == EX_RotationConst && Struct == TBaseStructure<FRotator>::Get())
			{
				*(FRotator*)Dest = Expr.Rotator;
				return true;
			}
			if (Expr.Token == EX_TransformConst && Struct == TBaseStructure<FTransform>::Get())
			{
				*(FTransform*)Dest = Expr.Transform;
				return true;
			}
			if (Expr.Token == EX_StructConst)
			{
				int32 ChildIndex = 0;
				for (FProperty* Member = Struct->PropertyLink; Member; Member = Member->PropertyLinkNext)
				{
					if (ShouldSkipStructLiteralMember(Member))
					{
						continue;
					}
					for (int32 ArrayIndex = 0; ArrayIndex < Member->ArrayDim; ++ArrayIndex)
					{
						if (!Expr.Children.IsValidIndex(ChildIndex))
						{
							return false;
						}
						if (!EvaluateLiteral(Member, Expr.Children[ChildIndex++], Member->ContainerPtrToValuePtr<void>(Dest, ArrayIndex)))
						{
							return false;
						}
					}
				}
				return true;
			}
			return false;
		}
		if (const FArrayProperty* ArrayProp = CastField<FArrayProperty>(Prop))
		{
			if (Expr.Token != EX_ArrayConst)
			{
				return false;
			}
			FScriptArrayHelper Helper(ArrayProp, Dest);
			for (const FKExprPtr& Element : Expr.Children)
			{
				const int32 Index = Helper.AddValue();
				if (!EvaluateLiteral(ArrayProp->Inner, Element, Helper.GetRawPtr(Index)))
				{
					return false;
				}
			}
			return true;
		}
		return false;
	}

	struct FScopedPropertyValue
	{
		explicit FScopedPropertyValue(const FProperty* InProp)
			: Prop(InProp)
		{
			Memory = FMemory::Malloc(FMath::Max(Prop->GetSize(), 1), Prop->GetMinAlignment());
			Prop->InitializeValue(Memory);
		}
		~FScopedPropertyValue()
		{
			Prop->DestroyValue(Memory);
			FMemory::Free(Memory);
		}
		const FProperty* Prop;
		void* Memory;
	};

	// Same node class choice as the palette (UBlueprintFunctionNodeSpawner::Create), without its cached operator spawners
	TSubclassOf<UK2Node_CallFunction> GetCallNodeClass(const UFunction* Function)
	{
		const bool bIsPure = Function->HasAllFunctionFlags(FUNC_BlueprintPure);
#if MEATLOAD_UE5
		if (TypePromoDebug::IsTypePromoEnabled() && FTypePromotion::IsFunctionPromotionReady(Function))
		{
			return UK2Node_PromotableOperator::StaticClass();
		}
#endif
		if (bIsPure && Function->HasMetaData(FBlueprintMetadata::MD_CommutativeAssociativeBinaryOperator))
		{
			return UK2Node_CommutativeAssociativeBinaryOperator::StaticClass();
		}
		if (Function->HasMetaData(FBlueprintMetadata::MD_MaterialParameterCollectionFunction))
		{
			return UK2Node_CallMaterialParameterCollectionFunction::StaticClass();
		}
		if (Function->HasMetaData(FBlueprintMetadata::MD_DataTablePin))
		{
			return UK2Node_CallDataTableFunction::StaticClass();
		}
		if (Function->HasMetaData(FBlueprintMetadata::MD_ArrayParam))
		{
			return UK2Node_CallArrayFunction::StaticClass();
		}
		return UK2Node_CallFunction::StaticClass();
	}

	// The UFunction an event stub hands to the ubergraph, with the entry offset it passes
	bool FindUbergraphEntry(const FKScript& Stub, const UFunction* UberFunc, int32& OutOffset)
	{
		for (const FKExprPtr& Statement : Stub.GetStatements())
		{
			if (Statement->IsCall() && Statement->Children.Num() >= 1)
			{
				const bool bCallsUber = Statement->Object == UberFunc
					|| (Statement->Token == EX_LocalVirtualFunction || Statement->Token == EX_VirtualFunction) && Statement->Name == UberFunc->GetFName();
				if (bCallsUber && Statement->Children[0]->IsLiteral())
				{
					OutOffset = (int32)Statement->Children[0]->Int;
					return true;
				}
			}
		}
		return false;
	}

	class FGraphBuilder
	{
	public:
		FGraphBuilder(UBlueprintGeneratedClass* InSourceClass, UBlueprint* InNewBP, UEdGraph* InGraph, const FKScript& InScript, bool bInUbergraph, const FRebuildOptions& InOptions, FRebuildResult& InResult)
			: SourceClass(InSourceClass)
			, NewBP(InNewBP)
			, Graph(InGraph)
			, Schema(GetDefault<UEdGraphSchema_K2>())
			, Script(InScript)
			, SourceFunction(InScript.GetFunction())
			, bUbergraph(bInUbergraph)
			, Options(InOptions)
			, Result(InResult)
		{
			Prescan();
		}

		// Function graph: walk from the entry node
		void BuildFunction(UK2Node_FunctionEntry* InEntry)
		{
			Entry = InEntry;
			for (UEdGraphNode* Node : Graph->Nodes)
			{
				if (UK2Node_FunctionResult* ExistingResult = Cast<UK2Node_FunctionResult>(Node))
				{
					PrimaryResult = ExistingResult;
					break;
				}
			}
			ApplyLocalDefaults();
			Roots.Add(Entry);
			UEdGraphPin* EntryThen = Entry->FindPin(UEdGraphSchema_K2::PN_Then);
			if (EntryThen)
			{
				// New function graphs come with the entry wired straight to the result node
				EntryThen->BreakAllPinLinks();
			}
			LinkExec(EntryThen, 0);
			Drain();
		}

		// Ubergraph: walk from one event node, after mapping its parameters to the persistent frame variables
		void BuildEvent(UK2Node_Event* EventNode, const FKScript& Stub, int32 EntryOffset)
		{
			MapEventParams(Stub, [EventNode](FName Param) { return EventNode->FindPin(Param, EGPD_Output); });
			BuildEntry(EventNode, EventNode->FindPin(UEdGraphSchema_K2::PN_Then), EntryOffset);
		}

		// The stub copies each parameter into a persistent frame variable that the ubergraph reads
		void MapEventParams(const FKScript& Stub, TFunctionRef<UEdGraphPin*(FName)> FindParamPin)
		{
			for (const FKExprPtr& Statement : Stub.GetStatements())
			{
				if (Statement->Token == EX_LetValueOnPersistentFrame && Statement->Property && Statement->Children.Num() == 1)
				{
					const FKExprPtr& Value = Statement->Children[0];
					if (Value->IsVariable() && Value->Property)
					{
						if (UEdGraphPin* ParamPin = FindParamPin(Value->Property->GetFName()))
						{
							EventParams.Add(Statement->Property->GetFName(), ParamPin);
						}
					}
				}
			}
		}

		bool IsAsyncEvent(FName FunctionName) const
		{
			return AsyncEventNames.Contains(FunctionName);
		}

		// Delegate events of an async node enter the graph through its output exec pins; false when the node wasn't built
		bool BuildAsyncEvent(FName FunctionName, const FKScript& Stub, int32 EntryOffset)
		{
			const FAsyncEntry* AsyncEntry = AsyncEntries.Find(FunctionName);
			if (!AsyncEntry || !AsyncEntry->Exec)
			{
				return false;
			}
			UEdGraphNode* Node = AsyncEntry->Exec->GetOwningNode();
			const FName SingleOutput = AsyncEntry->SingleOutput;
			MapEventParams(Stub, [Node, SingleOutput](FName Param) { return Node->FindPin(SingleOutput.IsNone() ? Param : SingleOutput, EGPD_Output); });
			BuildEntry(Node, AsyncEntry->Exec, EntryOffset);
			return true;
		}

		void BuildEntry(UEdGraphNode* Root, UEdGraphPin* Then, int32 EntryOffset)
		{
			Roots.AddUnique(Root);
			LinkExec(Then, EntryOffset);
			Drain();
		}

		// One timeline node per template; its update, finished and event track stubs enter the graph through its pins
		void AddTimelines()
		{
			for (const UTimelineTemplate* Template : SourceClass->Timelines)
			{
				if (!Template)
				{
					continue;
				}
				const FName TimelineVar = Template->GetVariableName();
				UK2Node_Timeline* Node = NewNode<UK2Node_Timeline>([TimelineVar](UK2Node_Timeline* N)
				{
					N->TimelineName = TimelineVar;
				});
				Roots.Add(Node);
				TimelineNodes.Add(TimelineVar, Node);
				TimelineEntries.Add(Template->GetUpdateFunctionName(), Node->GetUpdatePin());
				TimelineEntries.Add(Template->GetFinishedFunctionName(), Node->GetFinishedPin());
				TimelineOutputs.Add(Template->GetDirectionPropertyName(), Node->GetDirectionPin());
				for (const FTTEventTrack& Track : Template->EventTracks)
				{
					TimelineEntries.Add(Track.GetFunctionName(), Node->FindPin(Track.GetTrackName(), EGPD_Output));
				}
				auto AddOutputs = [this, Node](const auto& Tracks)
				{
					for (const auto& Track : Tracks)
					{
						TimelineOutputs.Add(Track.GetPropertyName(), Node->FindPin(Track.GetTrackName(), EGPD_Output));
					}
				};
				AddOutputs(Template->FloatTracks);
				AddOutputs(Template->VectorTracks);
				AddOutputs(Template->LinearColorTracks);
			}
		}

		UEdGraphPin* FindTimelineEntry(FName FunctionName) const
		{
			return TimelineEntries.FindRef(FunctionName);
		}

		void Finish()
		{
			for (const TPair<UEdGraphPin*, FName>& Pending : PendingInputs)
			{
				UEdGraphPin* Source = Producers.FindRef(Pending.Value);
				if (!Source)
				{
					Source = EventParams.FindRef(Pending.Value);
				}
				if (Source)
				{
					Link(Source, Pending.Key);
				}
				else
				{
					Warn(FString::Printf(TEXT("no producer for '%s'"), *Pending.Value.ToString()));
				}
			}
			PendingInputs.Reset();
			for (const FDeferredLiteral& Deferred : DeferredLiterals)
			{
				if (UEdGraphPin* Pin = Deferred.Node->FindPin(Deferred.PinName, EGPD_Input))
				{
					SetLiteral(Pin, Deferred.Expr, Deferred.Prop, false);
				}
			}
			DeferredLiterals.Reset();
			FoldExpandedNodes(Graph, CreatedNodes, Result.Warnings);
			for (const TPair<UEdGraphPin*, UEdGraphPin*>& Provisional : ProvisionalLinks)
			{
				UEdGraphPin* Source = Provisional.Value->LinkedTo.Num() == 1 ? Provisional.Value->LinkedTo[0] : nullptr;
				if (Source && !Schema->ArePinsCompatible(Source, Provisional.Value, nullptr))
				{
					Warn(FString::Printf(TEXT("could not link %s.%s to %s.%s"), *Source->GetOwningNode()->GetName(), *Source->PinName.ToString(),
						*Provisional.Value->GetOwningNode()->GetName(), *Provisional.Value->PinName.ToString()));
					Provisional.Value->BreakAllPinLinks();
				}
			}
			ProvisionalLinks.Reset();
			if (Options.bResolveMacros)
			{
				Result.Macros += ResolveMacros(Graph, CreatedNodes, Result.Warnings);
			}
			if (Options.bLayout)
			{
				LayoutGraphNodes(Roots, CreatedNodes);
			}
			Result.Nodes += CreatedNodes.Num();
		}

	private:
		// ---- Variables

		EVarKind Classify(const FProperty* Prop) const
		{
			if (!Prop)
			{
				return EVarKind::Unknown;
			}
			const UStruct* Owner = Prop->GetOwnerStruct();
			if (Owner && Owner->IsA<UClass>())
			{
				return EVarKind::Member;
			}
			if (Owner != SourceFunction)
			{
				return EVarKind::Unknown;
			}
			if (Prop->HasAnyPropertyFlags(CPF_Parm))
			{
				if (bUbergraph)
				{
					return EVarKind::Unknown;
				}
				const bool bOutput = Prop->HasAnyPropertyFlags(CPF_ReturnParm)
					|| (Prop->HasAnyPropertyFlags(CPF_OutParm) && !Prop->HasAnyPropertyFlags(CPF_ReferenceParm));
				return bOutput ? EVarKind::OutParam : EVarKind::Param;
			}
			const FName Name = Prop->GetFName();
			if (EventParams.Contains(Name))
			{
				return EVarKind::EventParam;
			}
			const FString NameString = Name.ToString();
			if (NameString.StartsWith(TEXT("Temp_")))
			{
				return EVarKind::TempVar;
			}
			if (NameString.StartsWith(TEXT("CallFunc_")) || NameString.StartsWith(TEXT("K2Node_")))
			{
				return EVarKind::NodeTemp;
			}
			return bUbergraph ? EVarKind::NodeTemp : EVarKind::UserLocal;
		}

		static FName VarName(const FKExprPtr& Expr)
		{
			return Expr ? Expr->GetVariableName() : NAME_None;
		}

		UClass* RemapClass(UClass* Class) const
		{
			return Class == SourceClass && NewBP->GeneratedClass ? NewBP->GeneratedClass.Get() : Class;
		}

		UFunction* RemapFunction(UFunction* Function) const
		{
			if (Function && Function->GetOwnerClass() == SourceClass && NewBP->SkeletonGeneratedClass)
			{
				if (UFunction* Mapped = NewBP->SkeletonGeneratedClass->FindFunctionByName(Function->GetFName()))
				{
					return Mapped;
				}
			}
			return Function;
		}

		// Static class of an object expression, to resolve virtual calls and external members
		UClass* GetExprClass(const FKExprPtr& InExpr) const
		{
			const FKExprPtr& Expr = StripImplicit(InExpr);
			if (!Expr)
			{
				return nullptr;
			}
			switch (Expr->Token)
			{
			case EX_Self:
				return SourceClass;
			case EX_ObjectConst:
				return Expr->Object ? Expr->Object->GetClass() : nullptr;
			case EX_DynamicCast:
			case EX_MetaCast:
				return Cast<UClass>(Expr->Object);
			case EX_InterfaceContext:
				return Expr->Children.Num() == 1 ? GetExprClass(Expr->Children[0]) : nullptr;
			case EX_Context:
			case EX_Context_FailSilent:
				return Expr->Children.Num() == 2 ? GetExprClass(Expr->Children[1]) : nullptr;
			default:
				break;
			}
			const FProperty* Prop = Expr->Property;
			if (Expr->IsCall())
			{
				if (const UFunction* Function = Cast<UFunction>(Expr->Object))
				{
					Prop = Function->GetReturnProperty();
				}
			}
			if (const FObjectPropertyBase* ObjectProp = CastField<FObjectPropertyBase>(Prop))
			{
				return ObjectProp->PropertyClass;
			}
			if (const FInterfaceProperty* InterfaceProp = CastField<FInterfaceProperty>(Prop))
			{
				return InterfaceProp->InterfaceClass;
			}
			return nullptr;
		}

		UFunction* ResolveFunction(const FKExpr& Call, const FKExprPtr& Context) const
		{
			if (UFunction* Direct = Cast<UFunction>(Call.Object))
			{
				return Direct;
			}
			UClass* Class = Context ? GetExprClass(Context) : SourceClass;
			return Class ? Class->FindFunctionByName(Call.Name) : nullptr;
		}

		bool IsImpureCall(const FKExprPtr& InExpr) const
		{
			const FKExprPtr& Expr = StripImplicit(InExpr);
			if (!Expr)
			{
				return false;
			}
			const FKExpr* Call = Expr.Get();
			FKExprPtr Context;
			if ((Expr->Token == EX_Context || Expr->Token == EX_Context_FailSilent) && Expr->Children.Num() == 2)
			{
				Context = Expr->Children[0];
				Call = Expr->Children[1].Get();
			}
			if (!Call->IsCall())
			{
				return false;
			}
			const UFunction* Function = ResolveFunction(*Call, Context);
			return !Function || !Function->HasAnyFunctionFlags(FUNC_BlueprintPure);
		}

		// Records which node temporaries come from pure expressions, so they can be built where they are consumed
		void Prescan()
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			for (const FKExprPtr& Statement : Statements)
			{
				if (Statement->Token == EX_Jump || Statement->Token == EX_JumpIfNot || Statement->Token == EX_PushExecutionFlow)
				{
					JumpTargets.Add((int32)Statement->Skip);
				}
			}
			FindLiteralTemps();
			for (int32 Index = 0; Index < Statements.Num(); ++Index)
			{
				FMultiGateMatch Gate;
				FAsyncMatch Async;
				if (MatchMultiGate(Index, Gate))
				{
					if (Classify(FindPropertyByVarName(Gate.DataVar)) == EVarKind::TempVar)
					{
						MultiGateResets.Add(Gate.DataVar, Index);
					}
					MultiGates.Add(Index, MoveTemp(Gate));
				}
				else if (MatchLoadAsset(Index, Async) || MatchAsyncAction(Index, Async))
				{
					for (const TPair<FName, FName>& Event : Async.Events)
					{
						AsyncEventNames.Add(Event.Key);
					}
				}
			}
			for (int32 Index = 0; Index < Statements.Num(); ++Index)
			{
				const FKExprPtr& Statement = Statements[Index];
				if (Statement->Token == EX_BindDelegate && Statement->Children.Num() == 2 && Classify(Statement->Children[0]->Property) == EVarKind::NodeTemp)
				{
					DelegateDefs.Add(VarName(Statement->Children[0]), Statement);
					continue;
				}
				if (IsLetToken(Statement->Token) && Statement->Children.Num() == 2)
				{
					const FKExprPtr& Target = Statement->Children[0];
					const FKExprPtr& Value = Statement->Children[1];
					if (Target->Token == EX_StructMemberContext && Target->Children.Num() == 1 && Classify(Target->Children[0]->Property) == EVarKind::NodeTemp)
					{
						TArray<TPair<FProperty*, FKExprPtr>>& Members = MakeStructDefs.FindOrAdd(VarName(Target->Children[0]));
						if (!Members.ContainsByPredicate([&Target](const TPair<FProperty*, FKExprPtr>& Pair) { return Pair.Key == Target->Property; }))
						{
							Members.Emplace(Target->Property, Value);
						}
						continue;
					}
					if (Classify(Target->Property) != EVarKind::NodeTemp)
					{
						continue;
					}
					if (IsImpureCastAt(Index))
					{
						ImpureCasts.Add(Index);
						Index += 2;
						continue;
					}
					if (!IsImpureCall(Value) && !PureDefs.Contains(VarName(Target)))
					{
						PureDefs.Add(VarName(Target), Value);
						AddPureOutputs(Value, VarName(Target));
					}
				}
				else if (Statement->Token == EX_SetArray && Statement->Children.Num() >= 1 && Classify(Statement->Children[0]->Property) == EVarKind::NodeTemp)
				{
					PureDefs.FindOrAdd(VarName(Statement->Children[0]), Statement);
				}
			}
		}

		// Out parameters of a pure call are produced by building the call that defines DefName
		void AddPureOutputs(const FKExprPtr& InValue, FName DefName)
		{
			const FKExprPtr& Value = StripImplicit(InValue);
			const FKExpr* Call = Value.Get();
			FKExprPtr Context;
			if ((Value->Token == EX_Context || Value->Token == EX_Context_FailSilent) && Value->Children.Num() == 2)
			{
				Context = Value->Children[0];
				Call = Value->Children[1].Get();
			}
			const UFunction* Function = Call->IsCall() ? ResolveFunction(*Call, Context) : nullptr;
			int32 ArgIndex = 0;
			for (TFieldIterator<FProperty> It(Function); Function && It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					continue;
				}
				const int32 Index = ArgIndex++;
				if (It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ReferenceParm) && Call->Children.IsValidIndex(Index))
				{
					const FName OutVar = VarName(StripImplicit(Call->Children[Index]));
					if (!OutVar.IsNone() && Classify(Call->Children[Index]->Property) == EVarKind::NodeTemp)
					{
						PureOutputDefs.Add(OutVar, DefName);
					}
				}
			}
		}

		// Functions start by assigning each local its default; those are the locals' defaults, not Set nodes
		void ApplyLocalDefaults()
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			for (int32 Index = 0; Statements.IsValidIndex(Index); ++Index)
			{
				const FKExpr& Statement = *Statements[Index];
				if (Statement.Token == EX_PushExecutionFlow && IsReturnOffset((int32)Statement.Skip))
				{
					continue;
				}
				const FProperty* Prop = IsLetToken(Statement.Token) && Statement.Children.Num() == 2 && Statement.Children[0]->IsVariable() ? Statement.Children[0]->Property : nullptr;
				const FKExprPtr& Literal = Prop ? StripImplicit(Statement.Children[1]) : nullptr;
				if (!Prop || Classify(Prop) != EVarKind::UserLocal || !Literal->IsLiteral()
					|| LocalDefaultNames.Contains(Prop->GetFName()))
				{
					break;
				}
				LocalDefaultNames.Add(Prop->GetFName());
				LocalDefaults.Add(Index);
				EnsureLocalVariable(Prop);
				FBPVariableDescription* Desc = FBlueprintEditorUtils::FindLocalVariable(NewBP, Graph, Prop->GetFName());
				FScopedPropertyValue Value(Prop);
				if (Desc && EvaluateLiteral(Prop, Literal, Value.Memory))
				{
					FBlueprintEditorUtils::PropertyValueToString_Direct(Prop, (const uint8*)Value.Memory, Desc->DefaultValue);
				}
			}
		}

		// Temporaries the compiler fills with one literal right before reading them: select options, literals for by-ref params
		void FindLiteralTemps()
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			TMap<FName, int32> LetCounts;
			TMap<FName, int32> LetIndices;
			for (int32 Index = 0; Index < Statements.Num(); ++Index)
			{
				const FKExpr& Statement = *Statements[Index];
				if (IsLetToken(Statement.Token) && Statement.Children.Num() == 2 && Statement.Children[0]->IsVariable()
					&& Classify(Statement.Children[0]->Property) == EVarKind::TempVar)
				{
					const FName Name = VarName(Statement.Children[0]);
					++LetCounts.FindOrAdd(Name);
					LetIndices.Add(Name, Index);
				}
			}
			for (const TPair<FName, int32>& Pair : LetCounts)
			{
				const int32 LetIndex = LetIndices[Pair.Key];
				const FKExprPtr& Value = Statements[LetIndex]->Children[1];
				const FKExpr& Stripped = *StripImplicit(Value);
				// Select copies its index into a temporary too; forward reads of other variables when nothing writes them in between
				const bool bForwardedVar = Stripped.IsVariable() && Classify(Stripped.Property) != EVarKind::TempVar;
				if (Pair.Value != 1 || (!Stripped.IsLiteral() && !bForwardedVar))
				{
					continue;
				}
				int32 TotalReads = 0;
				for (int32 Index = 0; Index < Statements.Num(); ++Index)
				{
					TotalReads += Index == LetIndex ? 0 : CountReads(*Statements[Index], Pair.Key);
				}
				// Every read must follow the assignment in the same straight run of code
				int32 RunReads = 0;
				for (int32 Index = LetIndex + 1; Statements.IsValidIndex(Index) && !JumpTargets.Contains(Statements[Index]->Offset); ++Index)
				{
					RunReads += CountReads(*Statements[Index], Pair.Key);
					const FKExpr& RunStatement = *Statements[Index];
					if (bForwardedVar && IsLetToken(RunStatement.Token) && RunStatement.Children.Num() == 2 && VarName(RunStatement.Children[0]) == Stripped.GetVariableName())
					{
						RunReads = -1;
						break;
					}
					if (IsControlFlow(Statements[Index]->Token))
					{
						break;
					}
				}
				if (TotalReads == RunReads)
				{
					LiteralTemps.Add(Pair.Key, Value);
				}
			}
		}

		// Let As = DynamicCast; Let bSuccess = ObjectToBool(As); JumpIfNot(bSuccess)
		bool IsImpureCastAt(int32 Index) const
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			if (!Statements.IsValidIndex(Index + 2))
			{
				return false;
			}
			const FKExpr& First = *Statements[Index];
			if (First.Children.Num() != 2)
			{
				return false;
			}
			if (!IsCastToken(First.Children[1]->Token))
			{
				return false;
			}
			const FKExpr& Second = *Statements[Index + 1];
			const FKExpr& Third = *Statements[Index + 2];
			if (!IsLetToken(Second.Token) || Second.Children.Num() != 2 || Second.Children[1]->Token != EX_Cast
				|| Second.Children[1]->Children.Num() != 1 || VarName(Second.Children[1]->Children[0]) != VarName(First.Children[0]))
			{
				return false;
			}
			// The fail output either jumps elsewhere or, when unwired, ends the path
			if (!((Third.Token == EX_JumpIfNot || Third.Token == EX_PopExecutionFlowIfNot) && Third.Children.Num() == 1
				&& VarName(Third.Children[0]) == VarName(Second.Children[0])))
			{
				return false;
			}
			// A pure cast whose success feeds a Branch compiles the same, but is evaluated again for each later consumer
			const FName AsName = VarName(First.Children[0]);
			for (int32 Later = Index + 3; Later < Statements.Num(); ++Later)
			{
				const FKExpr& Other = *Statements[Later];
				if (IsLetToken(Other.Token) && Other.Children.Num() == 2 && VarName(Other.Children[0]) == AsName && IsCastToken(Other.Children[1]->Token))
				{
					return false;
				}
			}
			return true;
		}

		// Cast nodes compile to these; the interface ones also appear as implicit conversions, so callers check the context
		static bool IsCastToken(EExprToken Token)
		{
			return Token == EX_DynamicCast || Token == EX_MetaCast || Token == EX_InterfaceToObjCast || Token == EX_CrossInterfaceCast || Token == EX_ObjToInterfaceCast;
		}

		// ---- Node creation

		template<typename NodeType>
		NodeType* NewNode(TFunctionRef<void(NodeType*)> Init, TSubclassOf<NodeType> NodeClass = NodeType::StaticClass())
		{
#if MEATLOAD_UE5
			FGraphNodeCreator<NodeType> Creator(*Graph);
			NodeType* Node = Creator.CreateNode(false, NodeClass);
			Init(Node);
			Creator.Finalize();
#else
			// UE4's FGraphNodeCreator can't create a subclass and UEdGraph::CreateNode is protected; same steps as both
			NodeType* Node = NewObject<NodeType>(Graph, NodeClass, NAME_None, RF_Transactional);
			if (Graph->HasAnyFlags(RF_Transient))
			{
				Node->SetFlags(RF_Transient);
			}
			Graph->AddNode(Node, false, false);
			Init(Node);
			Node->CreateNewGuid();
			Node->PostPlacedNewNode();
			if (Node->Pins.Num() == 0)
			{
				Node->AllocateDefaultPins();
			}
#endif
			CreatedNodes.Add(Node);
			return Node;
		}

		void Warn(const FString& Message)
		{
			const FString Full = FString::Printf(TEXT("%s: %s"), *SourceFunction->GetName(), *Message);
			UE_LOG(LogMeatloadGraph, Warning, TEXT("%s"), *Full);
			Result.Warnings.Add(Full);
		}

		void Link(UEdGraphPin* Source, UEdGraphPin* Target)
		{
			if (!Source || !Target)
			{
				return;
			}
			if (!Schema->TryCreateConnection(Source, Target))
			{
				// Object results and enum operands can be typed differently once expanded nodes are folded; checked again after folding
				const FName Category = Target->PinType.PinCategory;
				const bool bObjects = (Category == UEdGraphSchema_K2::PC_Object || Category == UEdGraphSchema_K2::PC_Byte) && Source->PinType.PinCategory == Category
					&& Source->Direction == EGPD_Output && Target->Direction == EGPD_Input && Target->LinkedTo.Num() == 0;
				if (bObjects)
				{
					Source->MakeLinkTo(Target);
					ProvisionalLinks.Emplace(Source, Target);
					return;
				}
				Warn(FString::Printf(TEXT("could not link %s.%s to %s.%s"),
					*Source->GetOwningNode()->GetName(), *Source->PinName.ToString(), *Target->GetOwningNode()->GetName(), *Target->PinName.ToString()));
			}
		}

		void SetLiteral(UEdGraphPin* Pin, const FKExprPtr& Expr, const FProperty* Prop, bool bAllowDefer = true)
		{
			if (bAllowDefer && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Wildcard)
			{
				// Operator pins get their type once the other inputs are linked
				DeferredLiterals.Add({ Pin->GetOwningNode(), Pin->PinName, Expr, Prop });
				return;
			}
			if (Prop)
			{
				// Wildcard parameters (array, set and map functions) are declared with a placeholder type
				FEdGraphPinType PropType;
				Schema->ConvertPropertyToPinType(Prop, PropType);
				if (PropType.PinCategory != Pin->PinType.PinCategory)
				{
					Prop = nullptr;
				}
			}
			if (!Prop)
			{
				// Pins without a backing property (Branch condition and the like) take simple literals by pin type
				const FKExpr& Literal = *StripImplicit(Expr);
				const FName Category = Pin->PinType.PinCategory;
				const bool bFloatToken = Literal.Token == EX_FloatConst || Literal.Token == EX_DoubleConst;
				FString Text;
				if (Category == UEdGraphSchema_K2::PC_Boolean)
				{
					Text = Literal.Int != 0 ? TEXT("true") : TEXT("false");
				}
				else if (UEnum* PinEnum = Category == UEdGraphSchema_K2::PC_Byte ? Cast<UEnum>(Pin->PinType.PinSubCategoryObject.Get()) : nullptr)
				{
					Text = PinEnum->GetNameStringByValue(Literal.Int);
				}
				else if (Category == UEdGraphSchema_K2::PC_Int || Category == UEdGraphSchema_K2::PC_Int64 || Category == UEdGraphSchema_K2::PC_Byte)
				{
					Text = LexToString(bFloatToken ? (int64)Literal.Double : Literal.Int);
				}
#if MEATLOAD_UE5
				else if (Category == UEdGraphSchema_K2::PC_Real)
#else
				else if (Category == UEdGraphSchema_K2::PC_Float)
#endif
				{
					Text = FString::SanitizeFloat(bFloatToken ? Literal.Double : (double)Literal.Int);
				}
				else if (Category == UEdGraphSchema_K2::PC_String)
				{
					Text = Literal.String;
				}
				else if (Category == UEdGraphSchema_K2::PC_Name)
				{
					Text = Literal.Token == EX_NameConst ? Literal.Name.ToString() : Literal.String;
				}
				else if ((Category == UEdGraphSchema_K2::PC_Object || Category == UEdGraphSchema_K2::PC_Class) && (Literal.Token == EX_ObjectConst || Literal.Token == EX_NoObject))
				{
					Schema->TrySetDefaultObject(*Pin, Literal.Object, false);
					return;
				}
				else
				{
					Warn(FString::Printf(TEXT("literal %s for pin '%s' has no type"), *Expr->Describe(), *Pin->PinName.ToString()));
					return;
				}
				Schema->TrySetDefaultValue(*Pin, Text, false);
				return;
			}
			FScopedPropertyValue Value(Prop);
			if (!EvaluateLiteral(Prop, Expr, Value.Memory))
			{
				Warn(FString::Printf(TEXT("unsupported literal %s for pin '%s'"), *Expr->Describe(), *Pin->PinName.ToString()));
				return;
			}
			if (const FObjectProperty* ObjectProp = CastField<FObjectProperty>(Prop))
			{
				Schema->TrySetDefaultObject(*Pin, ObjectProp->GetObjectPropertyValue(Value.Memory), false);
			}
			else if (const FClassProperty* ClassProp = CastField<FClassProperty>(Prop))
			{
				Schema->TrySetDefaultObject(*Pin, ClassProp->GetObjectPropertyValue(Value.Memory), false);
			}
			else if (CastField<FTextProperty>(Prop))
			{
				Schema->TrySetDefaultText(*Pin, *(const FText*)Value.Memory, false);
			}
			else
			{
				FString Text;
				const FNumericProperty* NumericProp = CastField<FNumericProperty>(Prop);
				if (NumericProp && NumericProp->IsFloatingPoint())
				{
					// The editor writes typed real defaults this way, e.g. 1.5 rather than 1.500000
					Text = FString::SanitizeFloat(NumericProp->GetFloatingPointPropertyValue(Value.Memory));
				}
				else
				{
					FBlueprintEditorUtils::PropertyValueToString_Direct(Prop, (const uint8*)Value.Memory, Text, Pin->GetOwningNode());
				}
				Schema->TrySetDefaultValue(*Pin, Text, false);
			}
		}

		void ConnectInput(UEdGraphPin* Pin, const FKExprPtr& InExpr, const FProperty* Prop)
		{
			const FKExprPtr& Expr = StripImplicit(InExpr);
			if (!Pin || !Expr)
			{
				return;
			}
			if (Expr->IsLiteral())
			{
				SetLiteral(Pin, Expr, Prop);
				return;
			}
			if (const FKExprPtr* Literal = Expr->IsVariable() ? LiteralTemps.Find(VarName(Expr)) : nullptr)
			{
				if (StripImplicit(*Literal)->IsLiteral())
				{
					SetLiteral(Pin, *Literal, Prop ? Prop : Expr->Property);
				}
				else
				{
					ConnectInput(Pin, *Literal, nullptr);
				}
				return;
			}
			if (Expr->Token == EX_Self && Pin->PinName == UEdGraphSchema_K2::PN_Self)
			{
				return;
			}
			FName PendingTemp;
			if (UEdGraphPin* Source = GetSourcePin(Expr, &PendingTemp))
			{
				Link(Source, Pin);
			}
			else if (!PendingTemp.IsNone())
			{
				PendingInputs.Emplace(Pin, PendingTemp);
			}
			else
			{
				Warn(FString::Printf(TEXT("unsupported input %s for pin '%s'"), *Expr->Describe(), *Pin->PinName.ToString()));
			}
		}

		UK2Node_TemporaryVariable* GetTempVar(const FProperty* Prop)
		{
			if (UK2Node_TemporaryVariable** Existing = TempVars.Find(Prop->GetFName()))
			{
				return *Existing;
			}
			FEdGraphPinType PinType;
			Schema->ConvertPropertyToPinType(Prop, PinType);
			UK2Node_TemporaryVariable* Node = NewNode<UK2Node_TemporaryVariable>([this, &PinType](UK2Node_TemporaryVariable* N)
			{
				N->VariableType = PinType;
				N->bIsPersistent = bUbergraph;
			});
			TempVars.Add(Prop->GetFName(), Node);
			return Node;
		}

		FGuid EnsureLocalVariable(const FProperty* Prop)
		{
			const FName Name = Prop->GetFName();
			FBPVariableDescription* Desc = FBlueprintEditorUtils::FindLocalVariable(NewBP, Graph, Name);
			if (!Desc)
			{
				FEdGraphPinType PinType;
				Schema->ConvertPropertyToPinType(Prop, PinType);
				FBlueprintEditorUtils::AddLocalVariable(NewBP, Graph, Name, PinType);
				Desc = FBlueprintEditorUtils::FindLocalVariable(NewBP, Graph, Name);
			}
			return Desc ? Desc->VarGuid : FGuid();
		}

		void SetVariableReference(UK2Node_Variable* Node, const FProperty* Prop, EVarKind Kind, const FKExprPtr& Context)
		{
			const FName Name = Prop->GetFName();
			if (Kind == EVarKind::UserLocal)
			{
				Node->VariableReference.SetLocalMember(Name, Graph->GetName(), EnsureLocalVariable(Prop));
			}
			else if (Context && StripImplicit(Context)->Token != EX_Self)
			{
				Node->VariableReference.SetExternalMember(Name, RemapClass(Prop->GetOwnerClass()));
			}
			else
			{
				Node->VariableReference.SetSelfMember(Name);
			}
		}

		UEdGraphPin* VariableSource(const FProperty* Prop, const FKExprPtr& Context, FName* OutPendingTemp)
		{
			const EVarKind Kind = Classify(Prop);
			const FName Name = Prop ? Prop->GetFName() : NAME_None;
			switch (Kind)
			{
			case EVarKind::Member:
			case EVarKind::UserLocal:
			{
				if (UEdGraphPin** TimelinePin = Kind == EVarKind::Member && (!Context || StripImplicit(Context)->Token == EX_Self) ? TimelineOutputs.Find(Name) : nullptr)
				{
					return *TimelinePin;
				}
				UK2Node_VariableGet* Node = NewNode<UK2Node_VariableGet>([this, Prop, Kind, &Context](UK2Node_VariableGet* N)
				{
					SetVariableReference(N, Prop, Kind, Context);
				});
				if (Context && StripImplicit(Context)->Token != EX_Self)
				{
					ConnectInput(Node->FindPin(UEdGraphSchema_K2::PN_Self), Context, nullptr);
				}
				return Node->FindPin(Name, EGPD_Output);
			}
			case EVarKind::Param:
				return Entry ? Entry->FindPin(Name, EGPD_Output) : nullptr;
			case EVarKind::EventParam:
				return EventParams.FindRef(Name);
			case EVarKind::TempVar:
				return GetTempVar(Prop)->GetVariablePin();
			case EVarKind::NodeTemp:
			{
				if (UEdGraphPin** Found = Producers.Find(Name))
				{
					return *Found;
				}
				if (BuildingTemps.Contains(Name))
				{
					Warn(FString::Printf(TEXT("cyclic definition of '%s'"), *Name.ToString()));
					return nullptr;
				}
				if (PureDefs.Contains(Name))
				{
					return BuildPureDef(Name, OutPendingTemp);
				}
				if (const FName* DefName = PureOutputDefs.Find(Name))
				{
					if (!Producers.Contains(*DefName) && !BuildingTemps.Contains(*DefName))
					{
						BuildPureDef(*DefName, OutPendingTemp);
					}
					if (UEdGraphPin** Built = Producers.Find(Name))
					{
						return *Built;
					}
				}
				if (const FKExprPtr* Bind = DelegateDefs.Find(Name))
				{
					UEdGraphPin* Pin = BuildDelegateSource(**Bind);
					if (Pin)
					{
						Producers.Add(Name, Pin);
					}
					return Pin;
				}
				if (MakeStructDefs.Contains(Name))
				{
					UEdGraphPin* Pin = BuildMakeStruct(Prop);
					if (Pin)
					{
						Producers.Add(Name, Pin);
					}
					return Pin;
				}
				if (OutPendingTemp)
				{
					*OutPendingTemp = Name;
				}
				return nullptr;
			}
			default:
				return nullptr;
			}
		}

		UEdGraphPin* BuildPureDef(FName Name, FName* OutPendingTemp)
		{
			const FKExprPtr Def = PureDefs[Name];
			BuildingTemps.Add(Name);
			UEdGraphPin* Pin = nullptr;
			if (Def->Token == EX_SetArray)
			{
				Pin = BuildMakeArray(*Def);
			}
			else if (IsCastToken(Def->Token) && Name.ToString().StartsWith(TEXT("K2Node_DynamicCast_")))
			{
				// A pure cast node, including casts from or to interfaces, which elsewhere are implicit conversions
				UK2Node_DynamicCast* CastNode = BuildCast(*Def);
				if (CastNode)
				{
					CastNode->SetPurity(true);
					Pin = CastNode->GetCastResultPin();
				}
			}
			else
			{
				Pin = GetSourcePin(Def, OutPendingTemp);
			}
			BuildingTemps.Remove(Name);
			if (Pin)
			{
				Producers.Add(Name, Pin);
			}
			return Pin;
		}

		UEdGraphPin* GetSourcePin(const FKExprPtr& InExpr, FName* OutPendingTemp)
		{
			const FKExprPtr& Expr = StripImplicit(InExpr);
			if (!Expr)
			{
				return nullptr;
			}
			if (Expr->IsVariable())
			{
				return Expr->Property ? VariableSource(Expr->Property, nullptr, OutPendingTemp) : nullptr;
			}
			if (Expr->IsCall())
			{
				UK2Node_CallFunction* Node = BuildCall(*Expr, nullptr, NAME_None, nullptr);
				return Node ? Node->GetReturnValuePin() : nullptr;
			}
			switch (Expr->Token)
			{
			case EX_Context:
			case EX_Context_FailSilent:
			{
				if (Expr->Children.Num() != 2)
				{
					return nullptr;
				}
				const FKExprPtr& Inner = Expr->Children[1];
				if (Inner->IsVariable() && Inner->Property)
				{
					return VariableSource(Inner->Property, Expr->Children[0], OutPendingTemp);
				}
				if (Inner->IsCall())
				{
					UK2Node_CallFunction* Node = BuildCall(*Inner, Expr->Children[0], NAME_None, nullptr);
					return Node ? Node->GetReturnValuePin() : nullptr;
				}
				return nullptr;
			}
			case EX_Self:
			{
				UK2Node_Self* Node = NewNode<UK2Node_Self>([](UK2Node_Self*) {});
				return Node->FindPin(UEdGraphSchema_K2::PN_Self);
			}
			case EX_StructMemberContext:
				return BuildBreakStruct(*Expr, OutPendingTemp);
			case EX_DynamicCast:
			case EX_MetaCast:
			{
				UK2Node_DynamicCast* Node = BuildCast(*Expr);
				if (Node)
				{
					Node->SetPurity(true);
				}
				return Node ? Node->GetCastResultPin() : nullptr;
			}
			case EX_Cast:
				if ((Expr->Byte == CST_ObjectToBool || Expr->Byte == CST_InterfaceToBool) && Expr->Children.Num() == 1)
				{
					// The success flag of a pure cast
					UEdGraphPin* CastResult = GetSourcePin(Expr->Children[0], OutPendingTemp);
					if (UK2Node_DynamicCast* CastNode = CastResult ? Cast<UK2Node_DynamicCast>(CastResult->GetOwningNode()) : nullptr)
					{
						return CastNode->GetBoolSuccessPin();
					}
				}
				return nullptr;
			case EX_SetArray:
				return BuildMakeArray(*Expr);
			case EX_SwitchValue:
				return BuildSelect(*Expr);
			case EX_ArrayGetByRef:
			{
				if (Expr->Children.Num() != 2)
				{
					return nullptr;
				}
				// The compiler inlines one Get node into every statement that reads it
				const FKExprPtr& ArrayExpr = StripImplicit(Expr->Children[0]);
				const FKExprPtr& IndexExpr = StripImplicit(Expr->Children[1]);
				const bool bReusable = ArrayExpr->IsVariable() && (IndexExpr->Children.Num() == 0) && (IndexExpr->IsVariable() || IndexExpr->IsLiteral());
				const FString Key = bReusable ? ArrayExpr->GetVariableName().ToString() + TEXT("|") + IndexExpr->Describe() : FString();
				if (UK2Node_GetArrayItem** Existing = Key.IsEmpty() ? nullptr : ArrayGets.Find(Key))
				{
					return (*Existing)->GetResultPin();
				}
				UK2Node_GetArrayItem* Node = NewNode<UK2Node_GetArrayItem>([](UK2Node_GetArrayItem*) {});
				ConnectInput(Node->GetTargetArrayPin(), Expr->Children[0], nullptr);
				ConnectInput(Node->GetIndexPin(), Expr->Children[1], nullptr);
				if (!Key.IsEmpty())
				{
					ArrayGets.Add(Key, Node);
				}
				return Node->GetResultPin();
			}
			case EX_ClassContext:
				return BuildClassDefault(*Expr);
			default:
				return nullptr;
			}
		}

		// EX_SwitchValue: index, (case value, result) pairs, default
		UEdGraphPin* BuildSelect(const FKExpr& Expr)
		{
			const int32 NumCases = Expr.NumCases;
			if (NumCases < 1 || Expr.Children.Num() != NumCases * 2 + 2)
			{
				return nullptr;
			}
			const FKExprPtr& IndexExpr = Expr.Children[0];
			const FKExpr& FirstCase = *StripImplicit(Expr.Children[1]);
			FEdGraphPinType IndexType;
			UEnum* IndexEnum = nullptr;
			if (FirstCase.Token == EX_True || FirstCase.Token == EX_False)
			{
				IndexType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
			}
			else if ((IndexEnum = GetPropertyEnum(GetExprProperty(IndexExpr))) != nullptr)
			{
				IndexType.PinCategory = UEdGraphSchema_K2::PC_Byte;
				IndexType.PinSubCategoryObject = IndexEnum;
			}
			else
			{
				IndexType.PinCategory = UEdGraphSchema_K2::PC_Int;
			}
			FEdGraphPinType ValueType;
			for (int32 Case = 0; Case < NumCases && ValueType.PinCategory.IsNone(); ++Case)
			{
				if (const FProperty* ValueProp = GetExprProperty(Expr.Children[2 + Case * 2]))
				{
					Schema->ConvertPropertyToPinType(ValueProp, ValueType);
				}
			}
			if (ValueType.PinCategory.IsNone())
			{
				return nullptr;
			}
			const int32 NumOptions = IndexType.PinCategory == UEdGraphSchema_K2::PC_Boolean ? 2 : NumCases;
			UK2Node_Select* Node = NewNode<UK2Node_Select>([&IndexType, IndexEnum, NumOptions](UK2Node_Select* N)
			{
				// The select node keeps these private; they decide the pins it allocates
				UClass* Class = UK2Node_Select::StaticClass();
				CastFieldChecked<FIntProperty>(Class->FindPropertyByName(TEXT("NumOptionPins")))->SetPropertyValue_InContainer(N, NumOptions);
				*Class->FindPropertyByName(TEXT("IndexPinType"))->ContainerPtrToValuePtr<FEdGraphPinType>(N) = IndexType;
				CastFieldChecked<FObjectProperty>(Class->FindPropertyByName(TEXT("Enum")))->SetObjectPropertyValue_InContainer(N, IndexEnum);
			});
			TArray<UEdGraphPin*> OptionPins;
			Node->GetOptionPins(OptionPins);
			for (UEdGraphPin* Option : OptionPins)
			{
				Option->PinType = ValueType;
			}
			Node->GetReturnValuePin()->PinType = ValueType;
			ConnectInput(Node->GetIndexPin(), IndexExpr, nullptr);
			for (int32 Case = 0; Case < NumCases; ++Case)
			{
				const FKExpr& CaseValue = *StripImplicit(Expr.Children[1 + Case * 2]);
				int32 OptionIndex = (int32)CaseValue.Int;
				if (IndexType.PinCategory == UEdGraphSchema_K2::PC_Boolean)
				{
					OptionIndex = CaseValue.Token == EX_True ? 1 : 0;
				}
				else if (IndexEnum)
				{
					OptionIndex = IndexEnum->GetIndexByValue(CaseValue.Int);
				}
				if (OptionPins.IsValidIndex(OptionIndex))
				{
					ConnectInput(OptionPins[OptionIndex], Expr.Children[2 + Case * 2], GetExprProperty(Expr.Children[2 + Case * 2]));
				}
			}
			return Node->GetReturnValuePin();
		}

		// The property an expression reads, or the return value of the function it calls
		const FProperty* GetExprProperty(const FKExprPtr& InExpr) const
		{
			const FKExprPtr& Expr = StripImplicit(InExpr);
			if (!Expr)
			{
				return nullptr;
			}
			if ((Expr->Token == EX_Context || Expr->Token == EX_Context_FailSilent) && Expr->Children.Num() == 2)
			{
				return GetExprProperty(Expr->Children[1]);
			}
			if (Expr->IsCall())
			{
				const UFunction* Function = Cast<UFunction>(Expr->Object);
				return Function ? Function->GetReturnProperty() : nullptr;
			}
			return Expr->Property;
		}

		// EX_ClassContext(class, EX_DefaultVariable): one Get Class Defaults node per class literal
		UEdGraphPin* BuildClassDefault(const FKExpr& Expr)
		{
			if (Expr.Children.Num() != 2 || !Expr.Children[1]->Property)
			{
				return nullptr;
			}
			const FKExprPtr& ClassExpr = StripImplicit(Expr.Children[0]);
			UClass* Class = ClassExpr->Token == EX_ObjectConst ? RemapClass(Cast<UClass>(ClassExpr->Object)) : nullptr;
			UK2Node_GetClassDefaults* Node = Class ? ClassDefaultNodes.FindRef(Class) : nullptr;
			if (!Node)
			{
				Node = NewNode<UK2Node_GetClassDefaults>([](UK2Node_GetClassDefaults*) {});
				UEdGraphPin* ClassPin = nullptr;
				for (UEdGraphPin* Pin : Node->Pins)
				{
					ClassPin = !ClassPin && Pin->Direction == EGPD_Input && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Class ? Pin : ClassPin;
				}
				if (Class)
				{
					Schema->TrySetDefaultObject(*ClassPin, Class, false);
					ClassDefaultNodes.Add(Class, Node);
				}
				else
				{
					ConnectInput(ClassPin, Expr.Children[0], nullptr);
				}
			}
			return Node->FindPin(Expr.Children[1]->Property->GetFName(), EGPD_Output);
		}

		// EX_BindDelegate(function, delegate var, object): the bound event's own delegate pin when it is in this graph
		UEdGraphPin* BuildDelegateSource(const FKExpr& Bind)
		{
			const FName FunctionName = Bind.Name;
			const FKExprPtr& Object = Bind.Children[1];
			if (StripImplicit(Object)->Token == EX_Self)
			{
				for (UEdGraphNode* Node : Graph->Nodes)
				{
					UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node);
					if (EventNode && EventNode->GetFunctionName() == FunctionName)
					{
						return EventNode->FindPin(UK2Node_Event::DelegateOutputName);
					}
				}
			}
			UK2Node_CreateDelegate* Node = NewNode<UK2Node_CreateDelegate>([](UK2Node_CreateDelegate*) {});
			ConnectInput(Node->GetObjectInPin(), Object, nullptr);
			Node->SetFunction(FunctionName);
			return Node->GetDelegateOutPin();
		}

		UEdGraphPin* BuildBreakStruct(const FKExpr& Expr, FName* OutPendingTemp)
		{
			if (!Expr.Property || Expr.Children.Num() != 1)
			{
				return nullptr;
			}
			// The broken value's own type: a member can be inherited, like FPlane's X from FVector
			const FStructProperty* SourceProp = CastField<FStructProperty>(GetExprProperty(Expr.Children[0]));
			UScriptStruct* Struct = SourceProp ? static_cast<UScriptStruct*>(SourceProp->Struct) : Cast<UScriptStruct>(Expr.Property->GetOwnerStruct());
			if (!Struct)
			{
				return nullptr;
			}
			const FName SourceVar = VarName(Expr.Children[0]);
			UK2Node* Node = SourceVar.IsNone() ? nullptr : BreakCache.FindRef(SourceVar);
			if (!Node)
			{
				// Structs with a native break function can't use the generic Break node
				const FString NativeBreak = Struct->GetMetaData(FBlueprintMetadata::MD_NativeBreakFunction);
				UFunction* BreakFunc = NativeBreak.IsEmpty() ? nullptr : FindObject<UFunction>(nullptr, *NativeBreak);
				if (BreakFunc)
				{
					Node = NewNode<UK2Node_CallFunction>([BreakFunc](UK2Node_CallFunction* N)
					{
						N->SetFromFunction(BreakFunc);
					});
				}
				else
				{
					Node = NewNode<UK2Node_BreakStruct>([Struct](UK2Node_BreakStruct* N)
					{
						N->StructType = Struct;
					});
				}
				for (UEdGraphPin* Pin : Node->Pins)
				{
					if (Pin->Direction == EGPD_Input && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Struct)
					{
						ConnectInput(Pin, Expr.Children[0], nullptr);
						break;
					}
				}
				if (!SourceVar.IsNone())
				{
					BreakCache.Add(SourceVar, Node);
				}
			}
			return Node->FindPin(Expr.Property->GetFName(), EGPD_Output);
		}

		UEdGraphPin* BuildMakeStruct(const FProperty* TempProp)
		{
			const FStructProperty* StructProp = CastField<FStructProperty>(TempProp);
			const TArray<TPair<FProperty*, FKExprPtr>>* Members = MakeStructDefs.Find(TempProp->GetFName());
			if (!StructProp || !Members)
			{
				return nullptr;
			}
			UK2Node_MakeStruct* Node = NewNode<UK2Node_MakeStruct>([StructProp](UK2Node_MakeStruct* N)
			{
				N->StructType = StructProp->Struct;
			});
			for (const TPair<FProperty*, FKExprPtr>& Member : *Members)
			{
				ConnectInput(Node->FindPin(Member.Key->GetFName(), EGPD_Input), Member.Value, Member.Key);
			}
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->Direction == EGPD_Output)
				{
					return Pin;
				}
			}
			return nullptr;
		}

		UEdGraphPin* BuildMakeArray(const FKExpr& SetArray)
		{
			const FArrayProperty* ArrayProp = SetArray.Children.Num() >= 1 ? CastField<FArrayProperty>(SetArray.Children[0]->Property) : nullptr;
			if (!ArrayProp)
			{
				return nullptr;
			}
			const int32 NumElements = SetArray.Children.Num() - 1;
			UK2Node_MakeArray* Node = NewNode<UK2Node_MakeArray>([](UK2Node_MakeArray*) {});
			for (int32 Index = 1; Index < NumElements; ++Index)
			{
				static_cast<IK2Node_AddPinInterface*>(Node)->AddInputPin();
			}
			FEdGraphPinType ArrayType;
			Schema->ConvertPropertyToPinType(ArrayProp, ArrayType);
			FEdGraphPinType ElementType = ArrayType;
			ElementType.ContainerType = EPinContainerType::None;
			for (UEdGraphPin* Pin : Node->Pins)
			{
				Pin->PinType = Pin->Direction == EGPD_Output ? ArrayType : ElementType;
			}
			for (int32 Index = 0; Index < NumElements; ++Index)
			{
				ConnectInput(Node->FindPin(FName(*FString::Printf(TEXT("[%d]"), Index)), EGPD_Input), SetArray.Children[Index + 1], ArrayProp->Inner);
			}
			return Node->GetOutputPin();
		}

		UK2Node_DynamicCast* BuildCast(const FKExpr& CastExpr)
		{
			UClass* TargetClass = RemapClass(Cast<UClass>(CastExpr.Object));
			if (!TargetClass || CastExpr.Children.Num() != 1)
			{
				return nullptr;
			}
			UK2Node_DynamicCast* Node = nullptr;
			if (CastExpr.Token == EX_MetaCast)
			{
				Node = NewNode<UK2Node_ClassDynamicCast>([TargetClass](UK2Node_ClassDynamicCast* N) { N->TargetType = TargetClass; });
			}
			else
			{
				Node = NewNode<UK2Node_DynamicCast>([TargetClass](UK2Node_DynamicCast* N) { N->TargetType = TargetClass; });
			}
			ConnectInput(Node->GetCastSourcePin(), CastExpr.Children[0], nullptr);
			return Node;
		}

		static int32 ExtractLatentLinkage(const FKExprPtr& Arg)
		{
			const FKExprPtr& Expr = StripImplicit(Arg);
			if (!Expr || Expr->Token != EX_StructConst)
			{
				return INDEX_NONE;
			}
			int32 ChildIndex = 0;
			for (FProperty* Member = FLatentActionInfo::StaticStruct()->PropertyLink; Member; Member = Member->PropertyLinkNext)
			{
				if (ShouldSkipStructLiteralMember(Member))
				{
					continue;
				}
				if (!Expr->Children.IsValidIndex(ChildIndex))
				{
					break;
				}
				const FKExprPtr& Value = Expr->Children[ChildIndex++];
				if (Member->GetFName() == GET_MEMBER_NAME_CHECKED(FLatentActionInfo, Linkage))
				{
					return Value->Token == EX_SkipOffsetConst ? (int32)Value->Skip : (int32)Value->Int;
				}
			}
			return INDEX_NONE;
		}

		UK2Node_CallFunction* BuildCall(const FKExpr& Call, const FKExprPtr& Context, FName ReturnVar, int32* OutLatentLinkage,
			TSubclassOf<UK2Node_CallFunction> NodeClass = nullptr, const FKExprPtr* SelfInput = nullptr)
		{
			UFunction* SourceFunc = ResolveFunction(Call, Context);
			if (!SourceFunc)
			{
				Warn(FString::Printf(TEXT("unresolved call %s"), *Call.Describe()));
				return nullptr;
			}
			UFunction* TargetFunc = RemapFunction(SourceFunc);
			// A non-virtual call to an overridable function an ancestor declares is a "Parent: Function" call
			const bool bSelfContext = !Context || StripImplicit(Context)->Token == EX_Self;
			if (!NodeClass && bSelfContext && (Call.Token == EX_FinalFunction || Call.Token == EX_LocalFinalFunction)
				&& SourceFunc->GetOwnerClass() != SourceClass && SourceClass->IsChildOf(SourceFunc->GetOwnerClass())
				&& !SourceFunc->HasAnyFunctionFlags(FUNC_Final | FUNC_Static))
			{
				NodeClass = UK2Node_CallParentFunction::StaticClass();
			}
			else
			{
				// Editor calls reference the class that first declares an overridden function
				while (UFunction* SuperFunc = TargetFunc->GetSuperFunction())
				{
					TargetFunc = SuperFunc;
				}
			}
			if (HasLostMetadata(TargetFunc))
			{
				TArray<FString> StructParams;
				int32 Index = 0;
				for (TFieldIterator<FProperty> It(SourceFunc); It && It->HasAnyPropertyFlags(CPF_Parm) && Call.Children.IsValidIndex(Index); ++It)
				{
					if (!It->HasAnyPropertyFlags(CPF_ReturnParm))
					{
						const FProperty* ArgProp = GetExprProperty(Call.Children[Index++]);
						if (It->IsA<FIntProperty>() && CastField<FStructProperty>(ArgProp))
						{
							StructParams.Add(It->GetName());
						}
					}
				}
				if (StructParams.Num() > 0)
				{
					RestoreCustomStructureParams(TargetFunc, StructParams);
				}
			}
			UK2Node_CallFunction* Node = NewNode<UK2Node_CallFunction>([TargetFunc](UK2Node_CallFunction* N)
			{
				N->SetFromFunction(TargetFunc);
			}, NodeClass ? NodeClass : GetCallNodeClass(TargetFunc));

			if (Context && !TargetFunc->HasAnyFunctionFlags(FUNC_Static))
			{
				ConnectInput(Node->FindPin(UEdGraphSchema_K2::PN_Self), SelfInput ? *SelfInput : Context, nullptr);
			}

			int32 ArgIndex = 0;
			for (TFieldIterator<FProperty> It(SourceFunc); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
			{
				FProperty* Param = *It;
				if (Param->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					continue;
				}
				if (!Call.Children.IsValidIndex(ArgIndex))
				{
					break;
				}
				const FKExprPtr& Arg = Call.Children[ArgIndex++];
				const FStructProperty* StructParam = CastField<FStructProperty>(Param);
				if (StructParam && StructParam->Struct == FLatentActionInfo::StaticStruct())
				{
					if (OutLatentLinkage)
					{
						*OutLatentLinkage = ExtractLatentLinkage(Arg);
					}
					continue;
				}
				UEdGraphPin* Pin = Node->FindPin(Param->GetFName());
				if (!Pin)
				{
					continue;
				}
				if (Pin->Direction == EGPD_Output)
				{
					const FName OutVar = VarName(StripImplicit(Arg));
					if (!OutVar.IsNone())
					{
						Producers.Add(OutVar, Pin);
					}
					continue;
				}
				// Function libraries pass their own __WorldContext parameter to world context pins automatically
				const bool bLibraryWorldContext = StripImplicit(Arg)->GetVariableName() == TEXT("__WorldContext")
					&& SourceFunc->GetMetaData(FBlueprintMetadata::MD_WorldContext) == Param->GetName();
				if (Pin->bHidden || bLibraryWorldContext || (StripImplicit(Arg)->Token == EX_Self && IsSelfDefaultParam(SourceFunc, Param)))
				{
					continue;
				}
				ConnectInput(Pin, Arg, Param);
			}

			if (!ReturnVar.IsNone())
			{
				if (UEdGraphPin* ReturnPin = Node->GetReturnValuePin())
				{
					Producers.Add(ReturnVar, ReturnPin);
				}
			}
			return Node;
		}

		// ---- Statements

		struct FStatementNode
		{
			UEdGraphPin* ExecIn = nullptr;
			UEdGraphPin* ExecOut = nullptr;
			int32 LatentLinkage = INDEX_NONE;
		};

		UK2Node_Variable* BuildVariableSet(const FKExprPtr& Target, const FKExprPtr& Value)
		{
			FKExprPtr Context;
			FKExprPtr VarExpr = Target;
			if ((Target->Token == EX_Context || Target->Token == EX_Context_FailSilent) && Target->Children.Num() == 2)
			{
				Context = Target->Children[0];
				VarExpr = Target->Children[1];
			}
			const FProperty* Prop = VarExpr->Property;
			const EVarKind Kind = Classify(Prop);
			if (!VarExpr->IsVariable() || (Kind != EVarKind::Member && Kind != EVarKind::UserLocal))
			{
				return nullptr;
			}
			UK2Node_VariableSet* Node = NewNode<UK2Node_VariableSet>([this, Prop, Kind, &Context](UK2Node_VariableSet* N)
			{
				SetVariableReference(N, Prop, Kind, Context);
			});
			if (Context && StripImplicit(Context)->Token != EX_Self)
			{
				ConnectInput(Node->FindPin(UEdGraphSchema_K2::PN_Self), Context, nullptr);
			}
			if (Value)
			{
				ConnectInput(Node->FindPin(Prop->GetFName(), EGPD_Input), Value, Prop);
			}
			return Node;
		}

		bool BuildStatement(const FKExprPtr& Statement, FStatementNode& Out)
		{
			if (BuildDelegateStatement(Statement, Out))
			{
				return true;
			}
			FKExprPtr CallExpr;
			FKExprPtr Context;
			FKExprPtr LetTarget;
			FKExprPtr LetValue;

			if (IsLetToken(Statement->Token) && Statement->Children.Num() == 2)
			{
				LetTarget = Statement->Children[0];
				LetValue = StripImplicit(Statement->Children[1]);
				if (IsImpureCall(LetValue))
				{
					CallExpr = LetValue;
				}
			}
			else
			{
				CallExpr = Statement;
			}

			if (CallExpr && (CallExpr->Token == EX_Context || CallExpr->Token == EX_Context_FailSilent) && CallExpr->Children.Num() == 2)
			{
				Context = CallExpr->Children[0];
				CallExpr = CallExpr->Children[1];
			}

			if (CallExpr && CallExpr->IsCall())
			{
				const EVarKind TargetKind = LetTarget ? Classify(LetTarget->Property) : EVarKind::Unknown;
				const bool bDirectTemp = LetTarget && (TargetKind == EVarKind::NodeTemp || TargetKind == EVarKind::Unknown) && LetTarget->IsVariable();
				UK2Node_CallFunction* CallNode = BuildCall(*CallExpr, Context, bDirectTemp ? VarName(LetTarget) : NAME_None, &Out.LatentLinkage);
				if (!CallNode)
				{
					return false;
				}
				Out.ExecIn = CallNode->GetExecPin();
				Out.ExecOut = UE::MeatloadCompat::GetThenPin(CallNode);
				if (!Out.ExecIn)
				{
					Out.ExecIn = FindExpandedExecInput(*CallExpr, Context, CallNode);
				}
				if (LetTarget && !bDirectTemp)
				{
					// A call whose result goes straight into a variable: call, then set
					FStatementNode SetNode;
					UEdGraphPin* ReturnPin = CallNode->GetReturnValuePin();
					if (BuildAssignment(LetTarget, nullptr, SetNode) && ReturnPin)
					{
						Link(ReturnPin, FindValueInput(SetNode.ExecIn->GetOwningNode()));
						if (Out.ExecOut)
						{
							Out.ExecOut->MakeLinkTo(SetNode.ExecIn);
						}
						Out.ExecOut = SetNode.ExecOut;
					}
				}
				return Out.ExecIn != nullptr;
			}

			if (LetTarget)
			{
				return BuildAssignment(LetTarget, LetValue, Out);
			}

			Warn(FString::Printf(TEXT("unsupported statement %s at %d"), *Statement->Describe(), Statement->Offset));
			return false;
		}

		// Add, Remove, Clear and Call on a multicast delegate property
		bool BuildDelegateStatement(const FKExprPtr& Statement, FStatementNode& Out)
		{
			TSubclassOf<UK2Node_BaseMCDelegate> NodeClass;
			switch (Statement->Token)
			{
			case EX_AddMulticastDelegate:
				NodeClass = UK2Node_AddDelegate::StaticClass();
				break;
			case EX_RemoveMulticastDelegate:
				NodeClass = UK2Node_RemoveDelegate::StaticClass();
				break;
			case EX_ClearMulticastDelegate:
				NodeClass = UK2Node_ClearDelegate::StaticClass();
				break;
			case EX_CallMulticastDelegate:
				NodeClass = UK2Node_CallDelegate::StaticClass();
				break;
			default:
				return false;
			}
			if (Statement->Children.Num() < 1)
			{
				return false;
			}
			FKExprPtr Context;
			FKExprPtr VarExpr = StripImplicit(Statement->Children[0]);
			if ((VarExpr->Token == EX_Context || VarExpr->Token == EX_Context_FailSilent) && VarExpr->Children.Num() == 2)
			{
				Context = VarExpr->Children[0];
				VarExpr = VarExpr->Children[1];
			}
			const FMulticastDelegateProperty* Prop = CastField<FMulticastDelegateProperty>(VarExpr->Property);
			if (!Prop)
			{
				Warn(FString::Printf(TEXT("unsupported delegate statement %s at %d"), *Statement->Describe(), Statement->Offset));
				return false;
			}
			const bool bSelf = !Context || StripImplicit(Context)->Token == EX_Self;
			UClass* OwnerClass = RemapClass(Prop->GetOwnerClass());
			UK2Node_BaseMCDelegate* Node = NewNode<UK2Node_BaseMCDelegate>([Prop, bSelf, OwnerClass](UK2Node_BaseMCDelegate* N)
			{
				N->SetFromProperty(Prop, bSelf, OwnerClass);
			}, NodeClass);
			if (!bSelf)
			{
				ConnectInput(Node->FindPin(UEdGraphSchema_K2::PN_Self), Context, nullptr);
			}
			if ((Statement->Token == EX_AddMulticastDelegate || Statement->Token == EX_RemoveMulticastDelegate) && Statement->Children.Num() == 2)
			{
				ConnectInput(Node->GetDelegatePin(), Statement->Children[1], nullptr);
			}
			if (const UFunction* Signature = Statement->Token == EX_CallMulticastDelegate ? Cast<UFunction>(Statement->Object) : nullptr)
			{
				int32 ArgIndex = 1;
				for (TFieldIterator<FProperty> It(Signature); It && It->HasAnyPropertyFlags(CPF_Parm) && Statement->Children.IsValidIndex(ArgIndex); ++It)
				{
					const FKExprPtr& Arg = Statement->Children[ArgIndex++];
					if (UEdGraphPin* Pin = Node->FindPin(It->GetFName(), EGPD_Input))
					{
						ConnectInput(Pin, Arg, *It);
					}
				}
			}
			Out.ExecIn = Node->GetExecPin();
			Out.ExecOut = UE::MeatloadCompat::GetThenPin(Node);
			return true;
		}

		// ExpandEnumAsExecs: the exec input named after the enum value passed for the expanded parameter
		UEdGraphPin* FindExpandedExecInput(const FKExpr& Call, const FKExprPtr& Context, UK2Node_CallFunction* Node)
		{
			const UFunction* Function = ResolveFunction(Call, Context);
			if (!Function || !Function->HasMetaData(FBlueprintMetadata::MD_ExpandEnumAsExecs))
			{
				return nullptr;
			}
			TArray<FString> Expanded;
			Function->GetMetaData(FBlueprintMetadata::MD_ExpandEnumAsExecs).ParseIntoArray(Expanded, TEXT(","));
			for (FString& Name : Expanded)
			{
				Name.TrimStartAndEndInline();
			}
			int32 ArgIndex = 0;
			for (TFieldIterator<FProperty> It(Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					continue;
				}
				const int32 Index = ArgIndex++;
				const bool bOutput = It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ReferenceParm);
				if (bOutput || !Expanded.Contains(It->GetName()) || !Call.Children.IsValidIndex(Index))
				{
					continue;
				}
				FKExprPtr Value = StripImplicit(Call.Children[Index]);
				if (const FKExprPtr* Literal = Value->IsVariable() ? LiteralTemps.Find(VarName(Value)) : nullptr)
				{
					Value = StripImplicit(*Literal);
				}
				UEnum* Enum = GetPropertyEnum(*It);
				if (Enum && Value->IsLiteral())
				{
					return Node->FindPin(FName(*Enum->GetNameStringByValue(GetLiteralInt(*Value))), EGPD_Input);
				}
			}
			return nullptr;
		}

		// Context(TimelineVar, Play/Stop/...): the matching exec input of the timeline node, which ends the thread
		UEdGraphPin* BuildTimelineInput(const FKExpr& Statement)
		{
			if (Statement.Token != EX_Context || Statement.Children.Num() != 2 || !Statement.Children[1]->IsCall())
			{
				return nullptr;
			}
			UK2Node_Timeline* Node = TimelineNodes.FindRef(VarName(Statement.Children[0]));
			if (!Node)
			{
				return nullptr;
			}
			const FKExpr& Call = *Statement.Children[1];
			const FName FunctionName = Call.Object ? Call.Object->GetFName() : Call.Name;
			UEdGraphPin* Pin = Node->FindPin(FunctionName, EGPD_Input);
			if (Pin && Pin == Node->GetSetNewTimePin() && Call.Children.Num() == 1)
			{
				ConnectInput(Node->GetNewTimePin(), Call.Children[0], nullptr);
			}
			return Pin && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec ? Pin : nullptr;
		}

		// Switch nodes: (CmpSuccess = NotEqual(Selection, Case); JumpIfNot CmpSuccess -> case)*, then the default
		UK2Node_Switch* BuildSwitch(int32 Index, TArray<TPair<UEdGraphPin*, int32>>& OutLinks)
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			const FKExpr& First = *Statements[Index];
			if (First.Token != EX_LetBool || First.Children.Num() != 2)
			{
				return nullptr;
			}
			const FName CmpVar = VarName(First.Children[0]);
			const FString CmpName = CmpVar.ToString();
			if (!CmpName.StartsWith(TEXT("K2Node_Switch")) || !CmpName.EndsWith(TEXT("_CmpSuccess")))
			{
				return nullptr;
			}
			TArray<TPair<FKExprPtr, int32>> Cases;
			FKExprPtr Selection;
			FName CompareName;
			int32 Cursor = Index;
			while (Statements.IsValidIndex(Cursor + 1))
			{
				const FKExpr& Let = *Statements[Cursor];
				const FKExpr& Jump = *Statements[Cursor + 1];
				if (Let.Token != EX_LetBool || Let.Children.Num() != 2 || VarName(Let.Children[0]) != CmpVar || (Cursor != Index && JumpTargets.Contains(Let.Offset)))
				{
					break;
				}
				const FKExprPtr& Compare = StripImplicit(Let.Children[1]);
				if (!Compare->IsCall() || Compare->Children.Num() != 2 || Jump.Token != EX_JumpIfNot || Jump.Children.Num() != 1 || VarName(Jump.Children[0]) != CmpVar
					|| !StripImplicit(Compare->Children[1])->IsLiteral())
				{
					break;
				}
				if (!Selection)
				{
					Selection = Compare->Children[0];
					CompareName = Compare->Object ? Compare->Object->GetFName() : Compare->Name;
				}
				Cases.Emplace(StripImplicit(Compare->Children[1]), (int32)Jump.Skip);
				Cursor += 2;
			}
			if (Cases.Num() == 0 || !Statements.IsValidIndex(Cursor))
			{
				return nullptr;
			}
			const FKExpr& After = *Statements[Cursor];
			const int32 DefaultTarget = After.Token == EX_Jump ? (int32)After.Skip : After.Offset;
			const bool bRealDefault = !IsReturnOffset(DefaultTarget, true);

			UK2Node_Switch* Node = nullptr;
			TArray<FName> CasePins;
			if (CmpName.StartsWith(TEXT("K2Node_SwitchInteger")))
			{
				int64 Min = MAX_int64;
				int64 Max = MIN_int64;
				for (const TPair<FKExprPtr, int32>& Case : Cases)
				{
					const int64 Value = GetLiteralInt(*Case.Key);
					Min = FMath::Min(Min, Value);
					Max = FMath::Max(Max, Value);
					CasePins.Add(*LexToString(Value));
				}
				Node = NewNode<UK2Node_SwitchInteger>([Min](UK2Node_SwitchInteger* N)
				{
					N->StartIndex = (int32)Min;
				});
				for (int64 Value = Min; Value <= Max; ++Value)
				{
					Node->AddPinToSwitchNode();
				}
			}
			else if (CmpName.StartsWith(TEXT("K2Node_SwitchString")) || CmpName.StartsWith(TEXT("K2Node_SwitchName")))
			{
				const bool bString = CmpName.StartsWith(TEXT("K2Node_SwitchString"));
				for (const TPair<FKExprPtr, int32>& Case : Cases)
				{
					CasePins.Add(bString ? FName(*Case.Key->String) : Case.Key->Name);
				}
				if (bString)
				{
					const bool bCaseSensitive = CompareName == TEXT("NotEqual_StrStr");
					Node = NewNode<UK2Node_SwitchString>([&CasePins, bCaseSensitive](UK2Node_SwitchString* N)
					{
						N->PinNames = CasePins;
						N->bIsCaseSensitive = bCaseSensitive;
					});
				}
				else
				{
					Node = NewNode<UK2Node_SwitchName>([&CasePins](UK2Node_SwitchName* N)
					{
						N->PinNames = CasePins;
					});
				}
			}
			else if (CmpName.StartsWith(TEXT("K2Node_SwitchEnum")))
			{
				UEnum* Enum = GetPropertyEnum(GetExprProperty(Selection));
				if (!Enum)
				{
					return nullptr;
				}
				for (const TPair<FKExprPtr, int32>& Case : Cases)
				{
					CasePins.Add(*Enum->GetNameStringByValue(GetLiteralInt(*Case.Key)));
				}
				Node = NewNode<UK2Node_SwitchEnum>([Enum, bRealDefault](UK2Node_SwitchEnum* N)
				{
					N->bHasDefaultPin = bRealDefault;
#if MEATLOAD_UE5
					N->SetEnum(Enum);
#else
					// UK2Node_SwitchEnum::SetEnum isn't exported in UE4 (MinimalAPI); same steps, on its public members
					N->Enum = Enum;
					N->EnumEntries.Empty();
					N->EnumFriendlyNames.Empty();
					if (Enum)
					{
						Enum->ConditionalPostLoad();
						for (int32 EnumIndex = 0; EnumIndex < Enum->NumEnums() - 1; ++EnumIndex)
						{
							if (!Enum->HasMetaData(TEXT("Hidden"), EnumIndex) && !Enum->HasMetaData(TEXT("Spacer"), EnumIndex))
							{
								N->EnumEntries.Add(FName(*Enum->GetNameStringByIndex(EnumIndex)));
								N->EnumFriendlyNames.Add(Enum->GetDisplayNameTextByIndex(EnumIndex));
							}
						}
					}
#endif
				});
			}
			if (!Node)
			{
				return nullptr;
			}
			ConnectInput(Node->GetSelectionPin(), Selection, nullptr);
			for (int32 Case = 0; Case < Cases.Num(); ++Case)
			{
				if (UEdGraphPin* Pin = Node->FindPin(CasePins[Case], EGPD_Output))
				{
					OutLinks.Emplace(Pin, Cases[Case].Value);
				}
				else
				{
					Warn(FString::Printf(TEXT("switch case '%s' has no pin"), *CasePins[Case].ToString()));
				}
			}
			if (UEdGraphPin* DefaultPin = Node->GetDefaultPin())
			{
				OutLinks.Emplace(DefaultPin, DefaultTarget);
			}
			return Node;
		}

		// Interface message: As = ObjToInterfaceCast(Obj); bSuccess = Cast(As); JumpIfNot bSuccess; Context(As, Call).
		// The fail path may only reset the call's outputs to literals before rejoining after the call
		UK2Node_CallFunction* BuildMessage(int32 Index, int32& OutNextIndex)
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			if (!Statements.IsValidIndex(Index + 4))
			{
				return nullptr;
			}
			const FKExpr& First = *Statements[Index];
			const FKExpr& Second = *Statements[Index + 1];
			const FKExpr& Third = *Statements[Index + 2];
			if (!IsLetToken(First.Token) || First.Children.Num() != 2)
			{
				return nullptr;
			}
			const FKExprPtr& CastExpr = First.Children[1];
			const FName AsVar = VarName(First.Children[0]);
			if (CastExpr->Token != EX_ObjToInterfaceCast || CastExpr->Children.Num() != 1
				|| !IsLetToken(Second.Token) || Second.Children.Num() != 2 || Second.Children[1]->Token != EX_Cast
				|| Second.Children[1]->Children.Num() != 1 || VarName(Second.Children[1]->Children[0]) != AsVar
				|| Third.Token != EX_JumpIfNot || Third.Children.Num() != 1 || VarName(Third.Children[0]) != VarName(Second.Children[0]))
			{
				return nullptr;
			}
			const FKExprPtr& CallStatement = Statements[Index + 3];
			FKExprPtr CallExpr = CallStatement;
			FName ReturnVar;
			if (IsLetToken(CallStatement->Token) && CallStatement->Children.Num() == 2)
			{
				if (Classify(CallStatement->Children[0]->Property) != EVarKind::NodeTemp)
				{
					return nullptr;
				}
				ReturnVar = VarName(CallStatement->Children[0]);
				CallExpr = StripImplicit(CallStatement->Children[1]);
			}
			if (CallExpr->Token != EX_Context || CallExpr->Children.Num() != 2 || !CallExpr->Children[1]->IsCall())
			{
				return nullptr;
			}
			const FKExprPtr& InterfaceContext = CallExpr->Children[0];
			if (InterfaceContext->Token != EX_InterfaceContext || InterfaceContext->Children.Num() != 1 || VarName(InterfaceContext->Children[0]) != AsVar)
			{
				return nullptr;
			}
			const int32 Continue = Statements[Index + 4]->Offset;
			for (int32 Fail = Script.FindStatementAt((int32)Third.Skip); Statements.IsValidIndex(Fail) && Statements[Fail]->Offset != Continue; ++Fail)
			{
				const FKExpr& Reset = *Statements[Fail];
				if (Reset.Token == EX_Jump)
				{
					if ((int32)Reset.Skip != Continue)
					{
						return nullptr;
					}
					break;
				}
				if (!IsLetToken(Reset.Token) || Reset.Children.Num() != 2 || !StripImplicit(Reset.Children[1])->IsLiteral())
				{
					return nullptr;
				}
			}
			UK2Node_CallFunction* Node = BuildCall(*CallExpr->Children[1], CallExpr->Children[0], ReturnVar, nullptr, UK2Node_Message::StaticClass(), &CastExpr->Children[0]);
			UEdGraphPin* Target = Node ? Node->FindPin(UEdGraphSchema_K2::PN_Self) : nullptr;
			if (Target && Target->LinkedTo.Num() == 0 && StripImplicit(CastExpr->Children[0])->Token == EX_Self)
			{
				// Message nodes don't default their target to self
				Link(GetSourcePin(CastExpr->Children[0], nullptr), Target);
			}
			OutNextIndex = Index + 4;
			return Node;
		}

		// ---- MultiGate and async nodes

		struct FMultiGateMatch
		{
			FName DataVar;
			FKExprPtr StartIndex;
			FKExprPtr Random;
			FKExprPtr Loop;
			TArray<int32> Targets;
		};

		struct FAsyncMatch
		{
			UClass* NodeClass = nullptr;
			const UFunction* Factory = nullptr;
			FKExprPtr FactoryCall;
			FName ProxyVar;
			// Event function name, exec output pin of the node
			TArray<TPair<FName, FName>> Events;
			// LoadAsset: the then pin's target; async actions continue after the activate call instead
			int32 ThenOffset = INDEX_NONE;
			int32 NextIndex = INDEX_NONE;
		};

		struct FAsyncEntry
		{
			UEdGraphPin* Exec = nullptr;
			// LoadAsset nodes have one output whatever the delegate parameter is called
			FName SingleOutput;
		};

		const FProperty* FindPropertyByVarName(FName Name) const
		{
			for (const FKExprPtr& Statement : Script.GetStatements())
			{
				if (IsLetToken(Statement->Token) && Statement->Children.Num() == 2 && VarName(Statement->Children[0]) == Name)
				{
					return Statement->Children[0]->Property;
				}
			}
			return nullptr;
		}

		// MultiGate compiles to a fixed block: first-run check, start index or GetUnmarkedBit, HasUnmarkedBit/loop/ClearAllBits,
		// MarkBit, then one (Index == N) test per output and a warning print
		bool MatchMultiGate(int32 Index, FMultiGateMatch& Out) const
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			const FKExpr& First = *Statements[Index];
			if (First.Token != EX_LetBool || First.Children.Num() != 2)
			{
				return false;
			}
			const FKExprPtr& FirstCompare = StripImplicit(First.Children[1]);
			if (!FirstCompare->IsCall() || FirstCompare->Children.Num() != 2 || GetCallName(*FirstCompare) != TEXT("NotEqual_BoolBool"))
			{
				return false;
			}
			const FString FirstRun = VarName(FirstCompare->Children[0]).ToString();
			if (!FirstRun.StartsWith(TEXT("K2Node_MultiGate")) || !FirstRun.EndsWith(TEXT("_FirstRun")))
			{
				return false;
			}
			const FName Scratch = VarName(First.Children[0]);
			FName IndexVar;
			for (int32 Cursor = Index + 1; Statements.IsValidIndex(Cursor) && Cursor < Index + 400; ++Cursor)
			{
				const FKExpr& Statement = *Statements[Cursor];
				const FKExprPtr Value = IsLetToken(Statement.Token) && Statement.Children.Num() == 2 ? StripImplicit(Statement.Children[1]) : FKExprPtr();
				const FName Called = Value && Value->IsCall() ? GetCallName(*Value) : (Statement.IsCall() ? GetCallName(Statement) : NAME_None);
				if (Value && Called == TEXT("Greater_IntInt") && !Out.StartIndex && Value->Children.Num() == 2)
				{
					Out.StartIndex = Value->Children[0];
				}
				else if (Value && Called == TEXT("GetUnmarkedBit") && Value->Children.Num() == 4 && Out.DataVar.IsNone())
				{
					Out.DataVar = VarName(Value->Children[0]);
					Out.Random = Value->Children[3];
					IndexVar = VarName(Statement.Children[0]);
				}
				else if (Statement.Token == EX_JumpIfNot && Statement.Children.Num() == 1 && VarName(Statement.Children[0]) != Scratch
					&& Statements.IsValidIndex(Cursor + 1) && Statements[Cursor + 1]->IsCall() && GetCallName(*Statements[Cursor + 1]) == TEXT("ClearAllBits"))
				{
					Out.Loop = Statement.Children[0];
				}
				else if (Value && Called == TEXT("EqualEqual_IntInt") && Value->Children.Num() == 2 && !IndexVar.IsNone() && VarName(Value->Children[0]) == IndexVar
					&& Statements.IsValidIndex(Cursor + 2) && Statements[Cursor + 1]->Token == EX_JumpIfNot)
				{
					if (GetLiteralInt(*StripImplicit(Value->Children[1])) != Out.Targets.Num())
					{
						return false;
					}
					const FKExpr& After = *Statements[Cursor + 2];
					Out.Targets.Add(After.Token == EX_Jump ? (int32)After.Skip : After.Offset);
					Cursor += 1;
				}
				else if (Called == TEXT("PrintWarning"))
				{
					return Out.StartIndex && Out.Random && Out.Loop && Out.Targets.Num() > 0;
				}
			}
			return false;
		}

		// Push(then); BindDelegate(OnLoaded event); LoadAsset(..., delegate, latent info); Pop
		bool MatchLoadAsset(int32 Index, FAsyncMatch& Out) const
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			if (!Statements.IsValidIndex(Index + 3) || Statements[Index]->Token != EX_PushExecutionFlow || Statements[Index + 1]->Token != EX_BindDelegate
				|| Statements[Index + 3]->Token != EX_PopExecutionFlow || !Statements[Index + 2]->IsCall() || Statements[Index + 1]->Children.Num() != 2)
			{
				return false;
			}
			const FKExpr& Bind = *Statements[Index + 1];
			const FKExprPtr& Call = Statements[Index + 2];
			const UFunction* Function = Cast<UFunction>(Call->Object);
			if (!Function || !Function->GetOwnerClass()->IsChildOf<UKismetSystemLibrary>()
				|| !Call->Children.ContainsByPredicate([&Bind](const FKExprPtr& Arg) { return VarName(Arg) == VarName(Bind.Children[0]); }))
			{
				return false;
			}
			const FName Name = Function->GetFName();
			if (Name == GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, LoadAsset))
			{
				Out.NodeClass = UK2Node_LoadAsset::StaticClass();
			}
			else if (Name == GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, LoadAssetClass))
			{
				Out.NodeClass = UK2Node_LoadAssetClass::StaticClass();
			}
#if MEATLOAD_UE5
			else if (Name == GET_FUNCTION_NAME_CHECKED(UKismetSystemLibrary, LoadAssets))
			{
				Out.NodeClass = UK2Node_LoadAssets::StaticClass();
			}
#endif
			else
			{
				return false;
			}
			Out.Factory = Function;
			Out.FactoryCall = Call;
			Out.Events.Emplace(Bind.Name, UEdGraphSchema_K2::PN_Completed);
			Out.ThenOffset = (int32)Statements[Index]->Skip;
			return true;
		}

		// Proxy = Factory(...); IsValid(Proxy) or end; (BindDelegate; Proxy.Delegate += event)*; Proxy.Activate()
		bool MatchAsyncAction(int32 Index, FAsyncMatch& Out) const
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			if (!Statements.IsValidIndex(Index + 3) || !IsLetToken(Statements[Index]->Token) || Statements[Index]->Children.Num() != 2)
			{
				return false;
			}
			const FKExprPtr& Call = StripImplicit(Statements[Index]->Children[1]);
			const UFunction* Factory = Call->IsCall() ? Cast<UFunction>(Call->Object) : nullptr;
			const FObjectPropertyBase* Return = Factory ? CastField<FObjectPropertyBase>(Factory->GetReturnProperty()) : nullptr;
			if (!Return || !Return->PropertyClass->IsChildOf<UBlueprintAsyncActionBase>() || !Factory->HasAnyFunctionFlags(FUNC_Static))
			{
				return false;
			}
			const FName ProxyVar = VarName(Statements[Index]->Children[0]);
			const FKExpr& Check = *Statements[Index + 1];
			const FKExpr& Stop = *Statements[Index + 2];
			const FKExprPtr CheckCall = IsLetToken(Check.Token) && Check.Children.Num() == 2 ? StripImplicit(Check.Children[1]) : FKExprPtr();
			if (!CheckCall || !CheckCall->IsCall() || GetCallName(*CheckCall) != TEXT("IsValid") || CheckCall->Children.Num() != 1 || VarName(CheckCall->Children[0]) != ProxyVar
				|| (Stop.Token != EX_PopExecutionFlowIfNot && Stop.Token != EX_JumpIfNot))
			{
				return false;
			}
			int32 Cursor = Index + 3;
			while (Statements.IsValidIndex(Cursor + 1) && Statements[Cursor]->Token == EX_BindDelegate && Statements[Cursor + 1]->Token == EX_AddMulticastDelegate)
			{
				const FKExpr& Bind = *Statements[Cursor];
				const FKExpr& Add = *Statements[Cursor + 1];
				const FKExprPtr& Target = Add.Children.Num() == 2 ? Add.Children[0] : FKExprPtr();
				if (!Target || Target->Token != EX_Context || Target->Children.Num() != 2 || VarName(Target->Children[0]) != ProxyVar
					|| Bind.Children.Num() != 2 || VarName(Add.Children[1]) != VarName(Bind.Children[0]))
				{
					return false;
				}
				Out.Events.Emplace(Bind.Name, VarName(Target->Children[1]));
				Cursor += 2;
			}
			const FKExpr* Activate = Statements.IsValidIndex(Cursor) ? Statements[Cursor].Get() : nullptr;
			if (!Activate || Activate->Token != EX_Context || Activate->Children.Num() != 2 || VarName(Activate->Children[0]) != ProxyVar || !Activate->Children[1]->IsCall())
			{
				return false;
			}
			Out.NodeClass = UK2Node_AsyncAction::StaticClass();
			Out.Factory = Factory;
			Out.FactoryCall = Call;
			Out.ProxyVar = ProxyVar;
			Out.NextIndex = Cursor + 1;
			return true;
		}

		UK2Node_MultiGate* GetMultiGate(int32 StartIndex)
		{
			if (UK2Node_MultiGate** Existing = MultiGateNodes.Find(StartIndex))
			{
				return *Existing;
			}
			const FMultiGateMatch& Gate = MultiGates[StartIndex];
			UK2Node_MultiGate* Node = NewNode<UK2Node_MultiGate>([](UK2Node_MultiGate*) {});
			MultiGateNodes.Add(StartIndex, Node);
			auto CountOuts = [Node]()
			{
				int32 Count = 0;
				for (const UEdGraphPin* Pin : Node->Pins)
				{
					Count += Pin->Direction == EGPD_Output && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec ? 1 : 0;
				}
				return Count;
			};
			while (CountOuts() < Gate.Targets.Num())
			{
				static_cast<IK2Node_AddPinInterface*>(Node)->AddInputPin();
			}
			ConnectInput(Node->FindPin(TEXT("IsRandom"), EGPD_Input), Gate.Random, nullptr);
			ConnectInput(Node->FindPin(TEXT("Loop"), EGPD_Input), Gate.Loop, nullptr);
			ConnectInput(Node->FindPin(TEXT("StartIndex"), EGPD_Input), Gate.StartIndex, nullptr);
			TArray<UEdGraphPin*> Outs;
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->Direction == EGPD_Output && Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec)
				{
					Outs.Add(Pin);
				}
			}
			for (int32 Out = 0; Out < Gate.Targets.Num() && Out < Outs.Num(); ++Out)
			{
				LinkExec(Outs[Out], Gate.Targets[Out]);
			}
			return Node;
		}

		// UE5 has UK2Node_AsyncAction::InitializeProxyFromFunction, UE4 sets the protected proxy fields the same way its node spawner does
#if MEATLOAD_UE5
		static void InitializeAsyncActionProxy(UK2Node_AsyncAction* Node, const UFunction* Factory)
		{
			Node->InitializeProxyFromFunction(Factory);
		}
#else
		struct FAsyncActionAccess : public UK2Node_AsyncAction
		{
			static void Initialize(UK2Node_AsyncAction* Node, const UFunction* Factory)
			{
				FAsyncActionAccess* Access = static_cast<FAsyncActionAccess*>(Node);
				Access->ProxyFactoryFunctionName = Factory->GetFName();
				Access->ProxyFactoryClass = Factory->GetOuterUClass();
				if (const FObjectProperty* ReturnProp = CastField<FObjectProperty>(Factory->GetReturnProperty()))
				{
					Access->ProxyClass = ReturnProp->PropertyClass;
				}
			}
		};
		static void InitializeAsyncActionProxy(UK2Node_AsyncAction* Node, const UFunction* Factory)
		{
			FAsyncActionAccess::Initialize(Node, Factory);
		}
#endif

		UK2Node* BuildAsync(const FAsyncMatch& Match)
		{
			const UFunction* Factory = Match.Factory;
			UK2Node* Node = Match.NodeClass == UK2Node_AsyncAction::StaticClass()
				? NewNode<UK2Node_AsyncAction>([Factory](UK2Node_AsyncAction* N) { InitializeAsyncActionProxy(N, Factory); })
				: NewNode<UK2Node>([](UK2Node*) {}, Match.NodeClass);
			int32 ArgIndex = 0;
			for (TFieldIterator<FProperty> It(Factory); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
			{
				if (It->HasAnyPropertyFlags(CPF_ReturnParm))
				{
					continue;
				}
				const int32 Arg = ArgIndex++;
				UEdGraphPin* Pin = Node->FindPin(It->GetFName(), EGPD_Input);
				if (!Pin || Pin->bHidden || !Match.FactoryCall->Children.IsValidIndex(Arg)
					|| (StripImplicit(Match.FactoryCall->Children[Arg])->Token == EX_Self && IsSelfDefaultParam(Factory, *It)))
				{
					continue;
				}
				ConnectInput(Pin, Match.FactoryCall->Children[Arg], *It);
			}
			if (!Match.ProxyVar.IsNone())
			{
				if (UEdGraphPin* ProxyPin = Node->FindPin(TEXT("AsyncAction"), EGPD_Output))
				{
					Producers.Add(Match.ProxyVar, ProxyPin);
				}
			}
			const UK2Node_LoadAsset* LoadNode = Cast<UK2Node_LoadAsset>(Node);
			for (const TPair<FName, FName>& Event : Match.Events)
			{
				FAsyncEntry& AsyncEntry = AsyncEntries.Add(Event.Key);
				AsyncEntry.Exec = Node->FindPin(Event.Value, EGPD_Output);
				for (const UEdGraphPin* Pin : LoadNode ? Node->Pins : TArray<UEdGraphPin*>())
				{
					if (Pin->Direction == EGPD_Output && Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Exec)
					{
						AsyncEntry.SingleOutput = Pin->PinName;
					}
				}
			}
			return Node;
		}

		static UEdGraphPin* FindValueInput(UEdGraphNode* Node)
		{
			if (UK2Node_AssignmentStatement* Assign = Cast<UK2Node_AssignmentStatement>(Node))
			{
				return Assign->GetValuePin();
			}
			if (UK2Node_VariableSet* Set = Cast<UK2Node_VariableSet>(Node))
			{
				return Set->FindPin(Set->GetVarName(), EGPD_Input);
			}
			return nullptr;
		}

		bool BuildAssignment(const FKExprPtr& Target, const FKExprPtr& Value, FStatementNode& Out)
		{
			const EVarKind Kind = Classify(Target->Property);
			if (Target->IsVariable() && Kind == EVarKind::TempVar)
			{
				UK2Node_AssignmentStatement* Node = NewNode<UK2Node_AssignmentStatement>([](UK2Node_AssignmentStatement*) {});
				Link(GetTempVar(Target->Property)->GetVariablePin(), Node->GetVariablePin());
				if (Value)
				{
					ConnectInput(Node->GetValuePin(), Value, Target->Property);
				}
				Out.ExecIn = Node->GetExecPin();
				Out.ExecOut = UE::MeatloadCompat::GetThenPin(Node);
				return true;
			}
			if (UK2Node_Variable* Node = BuildVariableSet(Target, Value))
			{
				Out.ExecIn = Node->GetExecPin();
				Out.ExecOut = UE::MeatloadCompat::GetThenPin(Node);
				return true;
			}
			Warn(FString::Printf(TEXT("unsupported assignment to %s at %d"), *Target->Describe(), Target->Offset));
			return false;
		}

		// ---- Control flow

		void LinkExec(UEdGraphPin* From, int32 Offset)
		{
			if (UEdGraphPin** Existing = EntryPins.Find(Offset))
			{
				if (From && *Existing)
				{
					From->MakeLinkTo(*Existing);
				}
				return;
			}
			Work.Emplace(From, Offset);
		}

		void Drain()
		{
			while (Work.Num() > 0)
			{
				const TPair<UEdGraphPin*, int32> Item = Work[0];
				Work.RemoveAt(0);
				if (UEdGraphPin** Existing = EntryPins.Find(Item.Value))
				{
					if (Item.Key && *Existing)
					{
						Item.Key->MakeLinkTo(*Existing);
					}
					continue;
				}
				WalkChain(Item.Key, Item.Value);
			}
		}

		UK2Node_FunctionResult* MakeResultNode()
		{
			if (PrimaryResult && !bPrimaryResultUsed)
			{
				bPrimaryResultUsed = true;
				return PrimaryResult;
			}
			UK2Node_FunctionResult* Template = PrimaryResult;
			UK2Node_FunctionResult* Node = NewNode<UK2Node_FunctionResult>([this, Template](UK2Node_FunctionResult* N)
			{
				if (Template)
				{
					N->FunctionReference = Template->FunctionReference;
					for (const TSharedPtr<FUserPinInfo>& PinInfo : Template->UserDefinedPins)
					{
						N->UserDefinedPins.Add(MakeShared<FUserPinInfo>(*PinInfo));
					}
				}
				else if (Entry)
				{
					N->FunctionReference = Entry->FunctionReference;
				}
			});
			if (!PrimaryResult)
			{
				PrimaryResult = Node;
				bPrimaryResultUsed = true;
			}
			return Node;
		}

		// True when the code at Offset only returns, following plain jumps
		bool IsReturnOffset(int32 Offset, bool bAllowPop = false) const
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			int32 Index = Script.FindStatementAt(Offset);
			for (int32 Guard = 0; Statements.IsValidIndex(Index) && Guard < 64; ++Guard)
			{
				const EExprToken Token = Statements[Index]->Token;
				if (Token == EX_Return || Token == EX_EndOfScript || (bAllowPop && Token == EX_PopExecutionFlow))
				{
					return true;
				}
				if (Token == EX_Jump)
				{
					Index = Script.FindStatementAt((int32)Statements[Index]->Skip);
					continue;
				}
				if (!IsNoOp(Token))
				{
					return false;
				}
				++Index;
			}
			return false;
		}

		void WalkChain(UEdGraphPin* From, int32 StartOffset)
		{
			const TArray<FKExprPtr>& Statements = Script.GetStatements();
			int32 Index = Script.FindStatementAt(StartOffset);
			TArray<int32> Unbound;
			TArray<TPair<const FProperty*, FKExprPtr>> ResultValues;
			int32 Guard = 0;

			// Binds every offset walked since the last node to the exec input reached now
			auto Arrive = [this, &Unbound, &From](UEdGraphPin* ExecIn)
			{
				for (int32 Offset : Unbound)
				{
					EntryPins.Add(Offset, ExecIn);
				}
				Unbound.Reset();
				if (From && ExecIn)
				{
					From->MakeLinkTo(ExecIn);
				}
			};

			while (Statements.IsValidIndex(Index) && ++Guard < 100000)
			{
				const FKExprPtr& Statement = Statements[Index];
				// Once out parameters are being assigned, the code up to the return belongs to this path's result node only
				if (ResultValues.Num() == 0)
				{
					if (UEdGraphPin** Existing = EntryPins.Find(Statement->Offset))
					{
						Arrive(*Existing);
						return;
					}
					Unbound.Add(Statement->Offset);
				}

				const EExprToken Token = Statement->Token;
				if (IsNoOp(Token))
				{
					++Index;
					continue;
				}
				if (Token == EX_Jump)
				{
					Index = Script.FindStatementAt((int32)Statement->Skip);
					continue;
				}
				if (Token == EX_Return || Token == EX_EndOfScript || Token == EX_PopExecutionFlow || Token == EX_ComputedJump)
				{
					if (!bUbergraph && ResultValues.Num() > 0)
					{
						UK2Node_FunctionResult* ResultNode = MakeResultNode();
						Arrive(ResultNode->GetExecPin());
						for (const TPair<const FProperty*, FKExprPtr>& Value : ResultValues)
						{
							ConnectInput(ResultNode->FindPin(Value.Key->GetFName(), EGPD_Input), Value.Value, Value.Key);
						}
						return;
					}
					Arrive(nullptr);
					return;
				}
				if (Token == EX_JumpIfNot || Token == EX_PopExecutionFlowIfNot)
				{
					UK2Node_IfThenElse* Branch = NewNode<UK2Node_IfThenElse>([](UK2Node_IfThenElse*) {});
					Arrive(Branch->GetExecPin());
					if (Statement->Children.Num() == 1)
					{
						ConnectInput(Branch->GetConditionPin(), Statement->Children[0], nullptr);
					}
					if (Statements.IsValidIndex(Index + 1))
					{
						LinkExec(UE::MeatloadCompat::GetThenPin(Branch), Statements[Index + 1]->Offset);
					}
					if (Token == EX_JumpIfNot)
					{
						LinkExec(Branch->GetElsePin(), (int32)Statement->Skip);
					}
					return;
				}
				if (MultiGates.Contains(Index))
				{
					Arrive(GetMultiGate(Index)->GetExecPin());
					return;
				}
				{
					FAsyncMatch Async;
					if (MatchLoadAsset(Index, Async) || MatchAsyncAction(Index, Async))
					{
						UK2Node* AsyncNode = BuildAsync(Async);
						Arrive(AsyncNode->GetExecPin());
						if (Async.NextIndex == INDEX_NONE)
						{
							LinkExec(UE::MeatloadCompat::GetThenPin(AsyncNode), Async.ThenOffset);
							return;
						}
						From = UE::MeatloadCompat::GetThenPin(AsyncNode);
						Index = Async.NextIndex;
						continue;
					}
				}
				if (Token == EX_PushExecutionFlow)
				{
					TArray<int32> Pushed;
					// A push that other code jumps to starts its own sequence, so the result doesn't depend on walk order
					for (bool bFirst = true; Statements.IsValidIndex(Index) && Statements[Index]->Token == EX_PushExecutionFlow
						&& (bFirst || !JumpTargets.Contains(Statements[Index]->Offset)); bFirst = false)
					{
						// The compiler pushes the return address as a prologue; only pushes to real code are sequence outputs
						if (!IsReturnOffset((int32)Statements[Index]->Skip))
						{
							Pushed.Add((int32)Statements[Index]->Skip);
						}
						if (Index != Script.FindStatementAt(Statement->Offset))
						{
							Unbound.Add(Statements[Index]->Offset);
						}
						++Index;
					}
					if (Pushed.Num() == 0)
					{
						continue;
					}
					UK2Node_ExecutionSequence* Sequence = NewNode<UK2Node_ExecutionSequence>([](UK2Node_ExecutionSequence*) {});
					for (int32 Extra = 2; Extra < Pushed.Num() + 1; ++Extra)
					{
						static_cast<IK2Node_AddPinInterface*>(Sequence)->AddInputPin();
					}
					Arrive(Sequence->GetExecPin());
					if (Statements.IsValidIndex(Index))
					{
						LinkExec(Sequence->GetThenPinGivenIndex(0), Statements[Index]->Offset);
					}
					for (int32 Output = 1; Output <= Pushed.Num(); ++Output)
					{
						LinkExec(Sequence->GetThenPinGivenIndex(Output), Pushed[Pushed.Num() - Output]);
					}
					return;
				}
				if (Token == EX_LetBool)
				{
					TArray<TPair<UEdGraphPin*, int32>> CaseLinks;
					if (UK2Node_Switch* Switch = BuildSwitch(Index, CaseLinks))
					{
						Arrive(Switch->GetExecPin());
						for (const TPair<UEdGraphPin*, int32>& CaseLink : CaseLinks)
						{
							LinkExec(CaseLink.Key, CaseLink.Value);
						}
						return;
					}
				}
				if (UEdGraphPin* TimelineInput = BuildTimelineInput(*Statement))
				{
					Arrive(TimelineInput);
					return;
				}
				if (Token == EX_BindDelegate && Statement->Children.Num() == 2 && Classify(Statement->Children[0]->Property) == EVarKind::NodeTemp)
				{
					++Index;
					continue;
				}
				if (IsLetToken(Token) && Statement->Children.Num() == 2)
				{
					const FKExprPtr& Target = Statement->Children[0];
					const EVarKind Kind = Classify(Target->Property);
					if (const int32* GateIndex = Target->IsVariable() ? MultiGateResets.Find(VarName(Target)) : nullptr)
					{
						// MultiGate's Reset input clears its data variable
						Arrive(GetMultiGate(*GateIndex)->FindPin(TEXT("Reset"), EGPD_Input));
						return;
					}
					if ((Target->IsVariable() && LiteralTemps.Contains(VarName(Target))) || LocalDefaults.Contains(Index))
					{
						++Index;
						continue;
					}
					int32 MessageNext = INDEX_NONE;
					if (UK2Node_CallFunction* Message = BuildMessage(Index, MessageNext))
					{
						Arrive(Message->GetExecPin());
						From = UE::MeatloadCompat::GetThenPin(Message);
						Index = MessageNext;
						continue;
					}
					if (!bUbergraph && Kind == EVarKind::OutParam)
					{
						ResultValues.RemoveAll([&Target](const TPair<const FProperty*, FKExprPtr>& Pair) { return Pair.Key == Target->Property; });
						ResultValues.Emplace(Target->Property, Statement->Children[1]);
						++Index;
						continue;
					}
					if (ImpureCasts.Contains(Index))
					{
						UK2Node_DynamicCast* CastNode = BuildCast(*Statement->Children[1]);
						if (CastNode)
						{
							CastNode->SetPurity(false);
							Producers.Add(VarName(Target), CastNode->GetCastResultPin());
							Producers.Add(VarName(Statements[Index + 1]->Children[0]), CastNode->GetBoolSuccessPin());
							Arrive(CastNode->GetExecPin());
							if (Statements.IsValidIndex(Index + 3))
							{
								LinkExec(CastNode->GetValidCastPin(), Statements[Index + 3]->Offset);
							}
							if (Statements[Index + 2]->Token == EX_JumpIfNot)
							{
								LinkExec(CastNode->GetInvalidCastPin(), (int32)Statements[Index + 2]->Skip);
							}
						}
						else
						{
							Warn(FString::Printf(TEXT("unsupported cast at %d"), Statement->Offset));
							Arrive(nullptr);
						}
						return;
					}
					const bool bPureTemp = Kind == EVarKind::NodeTemp && !IsImpureCall(Statement->Children[1]);
					const bool bStructMemberOfTemp = Target->Token == EX_StructMemberContext && Target->Children.Num() == 1
						&& Classify(Target->Children[0]->Property) == EVarKind::NodeTemp;
					if (bPureTemp || bStructMemberOfTemp)
					{
						++Index;
						continue;
					}
				}
				if (Token == EX_SetArray && Statement->Children.Num() >= 1 && Classify(Statement->Children[0]->Property) == EVarKind::NodeTemp)
				{
					++Index;
					continue;
				}

				FStatementNode Node;
				if (!BuildStatement(Statement, Node))
				{
					++Index;
					continue;
				}
				Arrive(Node.ExecIn);
				if (Node.LatentLinkage != INDEX_NONE)
				{
					LinkExec(Node.ExecOut, Node.LatentLinkage);
					return;
				}
				From = Node.ExecOut;
				++Index;
			}
			Arrive(nullptr);
		}

		UBlueprintGeneratedClass* SourceClass;
		UBlueprint* NewBP;
		UEdGraph* Graph;
		const UEdGraphSchema_K2* Schema;
		const FKScript& Script;
		const UFunction* SourceFunction;
		bool bUbergraph;
		const FRebuildOptions& Options;
		FRebuildResult& Result;

		UK2Node_FunctionEntry* Entry = nullptr;
		UK2Node_FunctionResult* PrimaryResult = nullptr;
		bool bPrimaryResultUsed = false;

		TMap<FName, UEdGraphPin*> EventParams;
		TMap<FName, UEdGraphPin*> Producers;
		TMap<FName, FKExprPtr> PureDefs;
		TMap<FName, TArray<TPair<FProperty*, FKExprPtr>>> MakeStructDefs;
		TSet<int32> ImpureCasts;
		TSet<int32> JumpTargets;
		TSet<FName> BuildingTemps;
		TMap<FName, UK2Node_TemporaryVariable*> TempVars;
		TMap<FName, UK2Node*> BreakCache;
		TMap<FName, FKExprPtr> LiteralTemps;
		TMap<FName, FKExprPtr> DelegateDefs;
		TMap<FName, FName> PureOutputDefs;
		TMap<FString, UK2Node_GetArrayItem*> ArrayGets;
		struct FDeferredLiteral
		{
			UEdGraphNode* Node;
			FName PinName;
			FKExprPtr Expr;
			const FProperty* Prop;
		};
		TArray<FDeferredLiteral> DeferredLiterals;
		TMap<int32, FMultiGateMatch> MultiGates;
		TMap<int32, UK2Node_MultiGate*> MultiGateNodes;
		TMap<FName, int32> MultiGateResets;
		TSet<FName> AsyncEventNames;
		TMap<FName, FAsyncEntry> AsyncEntries;
		TArray<int32> LocalDefaults;
		TSet<FName> LocalDefaultNames;
		TArray<TPair<UEdGraphPin*, UEdGraphPin*>> ProvisionalLinks;
		TMap<FName, UEdGraphPin*> TimelineOutputs;
		TMap<FName, UEdGraphPin*> TimelineEntries;
		TMap<FName, UK2Node_Timeline*> TimelineNodes;
		TMap<UClass*, UK2Node_GetClassDefaults*> ClassDefaultNodes;
		TMap<int32, UEdGraphPin*> EntryPins;
		TArray<TPair<UEdGraphPin*, int32>> Work;
		TArray<TPair<UEdGraphPin*, FName>> PendingInputs;
		TArray<UEdGraphNode*> Roots;
		TArray<UEdGraphNode*> CreatedNodes;
	};

	UK2Node_Event* FindEventNode(UBlueprint* NewBP, FName FunctionName)
	{
		for (UEdGraph* Page : NewBP->UbergraphPages)
		{
			for (UEdGraphNode* Node : Page->Nodes)
			{
				UK2Node_Event* EventNode = Cast<UK2Node_Event>(Node);
				if (EventNode && EventNode->GetFunctionName() == FunctionName)
				{
					return EventNode;
				}
			}
		}
		return nullptr;
	}

	UK2Node_FunctionEntry* FindFunctionEntry(UBlueprint* NewBP, FName FunctionName, UEdGraph*& OutGraph)
	{
		TArray<UEdGraph*> Graphs = NewBP->FunctionGraphs;
		for (const FBPInterfaceDescription& Interface : NewBP->ImplementedInterfaces)
		{
			Graphs.Append(Interface.Graphs);
		}
		for (UEdGraph* FunctionGraph : Graphs)
		{
			if (FunctionGraph->GetFName() != FunctionName)
			{
				continue;
			}
			for (UEdGraphNode* Node : FunctionGraph->Nodes)
			{
				if (UK2Node_FunctionEntry* Entry = Cast<UK2Node_FunctionEntry>(Node))
				{
					OutGraph = FunctionGraph;
					return Entry;
				}
			}
		}
		return nullptr;
	}

	// Graphs that already have nodes besides their terminators were authored by something else, leave them alone
	bool IsStubGraph(const UEdGraph* Graph)
	{
		for (const UEdGraphNode* Node : Graph->Nodes)
		{
			if (!Node->IsA<UK2Node_FunctionEntry>() && !Node->IsA<UK2Node_FunctionResult>())
			{
				return false;
			}
		}
		return true;
	}
}

FRebuildResult RebuildGraphs(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP, const FRebuildOptions& Options)
{
	FRebuildResult Result;
	if (!SourceClass || !NewBP)
	{
		return Result;
	}

	// Nodes resolve members through the skeleton class, so it has to know the copied variables and functions
	FKismetEditorUtilities::CompileBlueprint(NewBP, EBlueprintCompileOptions::RegenerateSkeletonOnly | EBlueprintCompileOptions::SkipGarbageCollection);

	// The editor adds parent calls to new override graphs and default events; where the class has bytecode it says where the real ones are.
	// Without bytecode (an override that only called its parent was pruned) the editor's default stays.
	TSet<FName> CompiledNames;
	for (TFieldIterator<UFunction> FuncIt(SourceClass, EFieldIteratorFlags::ExcludeSuper); FuncIt; ++FuncIt)
	{
		CompiledNames.Add(FuncIt->GetFName());
	}
	TArray<UEdGraph*> AllGraphs;
	NewBP->GetAllGraphs(AllGraphs);
	for (UEdGraph* Graph : AllGraphs)
	{
		const bool bUbergraph = NewBP->UbergraphPages.Contains(Graph);
		TArray<UEdGraphNode*> ParentCalls = Graph->Nodes.FilterByPredicate([&](const UEdGraphNode* Node)
		{
			if (!Node->IsA<UK2Node_CallParentFunction>())
			{
				return false;
			}
			if (!bUbergraph)
			{
				return CompiledNames.Contains(Graph->GetFName());
			}
			const UEdGraphPin* Exec = Node->FindPin(UEdGraphSchema_K2::PN_Execute, EGPD_Input);
			const UK2Node_Event* Event = Exec && Exec->LinkedTo.Num() == 1 ? Cast<UK2Node_Event>(Exec->LinkedTo[0]->GetOwningNode()) : nullptr;
			return !Event || CompiledNames.Contains(Event->GetFunctionName());
		});
		for (UEdGraphNode* Node : ParentCalls)
		{
			Graph->RemoveNode(Node);
		}
		// A kept parent call in a graph without bytecode gets no rebuild, so lay it out here
		if (!bUbergraph && !CompiledNames.Contains(Graph->GetFName()) && Options.bLayout
			&& Graph->Nodes.ContainsByPredicate([](const UEdGraphNode* Node) { return Node->IsA<UK2Node_CallParentFunction>(); }))
		{
			TArray<UEdGraphNode*> Entries = Graph->Nodes.FilterByPredicate([](const UEdGraphNode* Node) { return Node->IsA<UK2Node_FunctionEntry>(); });
			TArray<UEdGraphNode*> Others = Graph->Nodes.FilterByPredicate([](const UEdGraphNode* Node) { return !Node->IsA<UK2Node_FunctionEntry>(); });
			LayoutGraphNodes(Entries, Others);
		}
	}

	UFunction* UberFunc = SourceClass->UberGraphFunction;
	FKScript UberScript;
	FString Error;
	const bool bHasUbergraph = UberFunc && UberScript.Parse(UberFunc, Error);
	if (UberFunc && !bHasUbergraph)
	{
		Result.Warnings.Add(Error);
	}

	TUniquePtr<FGraphBuilder> UberBuilder;
	TArray<TPair<UFunction*, int32>> DeferredEvents;
	if (bHasUbergraph && NewBP->UbergraphPages.Num() > 0)
	{
		UberBuilder = MakeUnique<FGraphBuilder>(SourceClass, NewBP, NewBP->UbergraphPages[0], UberScript, true, Options, Result);
		UberBuilder->AddTimelines();
		++Result.Graphs;
	}
	for (TFieldIterator<UFunction> FuncIt(SourceClass, EFieldIteratorFlags::ExcludeSuper); FuncIt; ++FuncIt)
	{
		UFunction* Function = *FuncIt;
		if (Function == UberFunc || Function->HasAnyFunctionFlags(FUNC_Delegate))
		{
			continue;
		}

		FKScript Script;
		if (!Script.Parse(Function, Error))
		{
			Result.Warnings.Add(Error);
			continue;
		}

		int32 EntryOffset = INDEX_NONE;
		if (bHasUbergraph && FindUbergraphEntry(Script, UberFunc, EntryOffset))
		{
			if (UberBuilder && UberBuilder->IsAsyncEvent(Function->GetFName()))
			{
				// Async node events need the node, which the walk of another event creates
				DeferredEvents.Emplace(Function, EntryOffset);
				continue;
			}
			UK2Node_Event* EventNode = FindEventNode(NewBP, Function->GetFName());
			if (!EventNode)
			{
				EventNode = FindBoundEvent(SourceClass, NewBP, Function->GetFName());
			}
			UEdGraphPin* TimelinePin = !EventNode && UberBuilder ? UberBuilder->FindTimelineEntry(Function->GetFName()) : nullptr;
			if (!UberBuilder || (!EventNode && !TimelinePin))
			{
				Result.Warnings.Add(FString::Printf(TEXT("%s: no event node in the copy"), *Function->GetName()));
				continue;
			}
			if (EventNode)
			{
				UberBuilder->BuildEvent(EventNode, Script, EntryOffset);
			}
			else
			{
				UberBuilder->BuildEntry(TimelinePin->GetOwningNode(), TimelinePin, EntryOffset);
			}
			continue;
		}

		UEdGraph* FunctionGraph = nullptr;
		UK2Node_FunctionEntry* Entry = FindFunctionEntry(NewBP, Function->GetFName(), FunctionGraph);
		if (!Entry || !IsStubGraph(FunctionGraph))
		{
			continue;
		}
		FGraphBuilder Builder(SourceClass, NewBP, FunctionGraph, Script, false, Options, Result);
		Builder.BuildFunction(Entry);
		Builder.Finish();
		++Result.Graphs;
	}

	for (const TPair<UFunction*, int32>& Deferred : DeferredEvents)
	{
		FKScript Script;
		if (!Script.Parse(Deferred.Key, Error))
		{
			Result.Warnings.Add(Error);
			continue;
		}
		UK2Node_Event* EventNode = FindEventNode(NewBP, Deferred.Key->GetFName());
		if (UberBuilder->BuildAsyncEvent(Deferred.Key->GetFName(), Script, Deferred.Value))
		{
			// The copy made a custom event for the async node's internal delegate
			if (EventNode)
			{
				EventNode->GetGraph()->RemoveNode(EventNode);
			}
		}
		else if (EventNode)
		{
			UberBuilder->BuildEvent(EventNode, Script, Deferred.Value);
		}
	}

	if (UberBuilder)
	{
		UberBuilder->Finish();
	}

	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(NewBP);
	UE_LOG(LogMeatloadGraph, Display, TEXT("Rebuilt %d graph(s) with %d node(s) and %d macro(s) for '%s', %d warning(s)"),
		Result.Graphs, Result.Nodes, Result.Macros, *NewBP->GetPathName(), Result.Warnings.Num());
	return Result;
}
}
