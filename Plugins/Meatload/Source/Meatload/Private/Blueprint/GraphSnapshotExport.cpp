// Exports a canonical JSON snapshot of a blueprint, reduced to what survives cooking, for comparing a rebuilt blueprint to its source

#include "Blueprint/BlueprintReconstruction.h"
#include "MeatloadCompat.h"

#include "Blueprint/GraphLayout.h"
#include "K2Node_CreateDelegate.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphNode_Comment.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/InheritableComponentHandler.h"
#include "Components/ActorComponent.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "K2Node_CallFunction.h"
#include "K2Node_ComponentBoundEvent.h"
#include "K2Node_Composite.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Event.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Knot.h"
#include "K2Node_MacroInstance.h"
#include "K2Node_StructOperation.h"
#include "K2Node_Tunnel.h"
#include "K2Node_Variable.h"

namespace UE::Meatload
{
namespace
{
	constexpr int32 SnapshotFormatVersion = 3;

	// Reroutes and collapsed graph boundaries compile away, so links are followed through them
	bool IsPassThrough(const UEdGraphNode* Node)
	{
		if (Node->IsA<UK2Node_Knot>() || Node->IsA<UK2Node_Composite>())
		{
			return true;
		}
		if (const UK2Node_Tunnel* Tunnel = Cast<UK2Node_Tunnel>(Node))
		{
			return Cast<UK2Node_Composite>(Tunnel->InputSinkNode) || Cast<UK2Node_Composite>(Tunnel->OutputSourceNode);
		}
		return false;
	}

	// Links that pass through reroute knots, with the knot positions, for the layout checks
	void CollectKnotRoutes(const UEdGraphPin* Pin, const TArray<FIntPoint>& Points, const TMap<const UEdGraphNode*, FString>& NodeIds, TArray<TSharedPtr<FJsonValue>>& OutRoutes)
	{
		for (const UEdGraphPin* Linked : Pin->LinkedTo)
		{
			if (const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Linked->GetOwningNode()))
			{
				if (Points.Num() < 16)
				{
					TArray<FIntPoint> More = Points;
					More.Add(FIntPoint(Knot->NodePosX, Knot->NodePosY) + GetKnotPinOffset());
					CollectKnotRoutes(Knot->GetOutputPin(), More, NodeIds, OutRoutes);
				}
				continue;
			}
			const FString* Id = NodeIds.Find(Linked->GetOwningNode());
			if (!Id || Points.Num() == 0)
			{
				continue;
			}
			TSharedRef<FJsonObject> Route = MakeShared<FJsonObject>();
			Route->SetStringField(TEXT("Link"), *Id + TEXT(".") + Linked->PinName.ToString());
			TArray<TSharedPtr<FJsonValue>> PointValues;
			for (const FIntPoint& Point : Points)
			{
				PointValues.Add(MakeShared<FJsonValueArray>(TArray<TSharedPtr<FJsonValue>>{ MakeShared<FJsonValueNumber>(Point.X), MakeShared<FJsonValueNumber>(Point.Y) }));
			}
			Route->SetArrayField(TEXT("Points"), PointValues);
			OutRoutes.Add(MakeShared<FJsonValueObject>(Route));
		}
	}

	// The pin on the other side of a pass-through node, for a pin on that node
	const UEdGraphPin* CrossPassThrough(const UEdGraphPin* Pin)
	{
		const UEdGraphNode* Node = Pin->GetOwningNode();
		if (const UK2Node_Knot* Knot = Cast<UK2Node_Knot>(Node))
		{
			return Pin->Direction == EGPD_Input ? Knot->GetOutputPin() : Knot->GetInputPin();
		}
		if (const UK2Node_Tunnel* Tunnel = Cast<UK2Node_Tunnel>(Node))
		{
			const UK2Node_Tunnel* Target = Pin->Direction == EGPD_Input ? Tunnel->InputSinkNode : Tunnel->OutputSourceNode;
			if (Target)
			{
				return Target->FindPin(Pin->PinName, Pin->Direction == EGPD_Input ? EGPD_Output : EGPD_Input);
			}
		}
		return nullptr;
	}

	// The real pins Pin is linked to, following links through pass-through nodes
	void ResolveLinks(const UEdGraphPin* Pin, TSet<const UEdGraphPin*>& Visited, TArray<const UEdGraphPin*>& OutPins)
	{
		for (const UEdGraphPin* Linked : Pin->LinkedTo)
		{
			if (!Linked || Visited.Contains(Linked))
			{
				continue;
			}
			Visited.Add(Linked);
			if (IsPassThrough(Linked->GetOwningNode()))
			{
				if (const UEdGraphPin* Across = CrossPassThrough(Linked))
				{
					Visited.Add(Across);
					ResolveLinks(Across, Visited, OutPins);
				}
			}
			else
			{
				OutPins.AddUnique(Linked);
			}
		}
	}

	TArray<const UEdGraphPin*> ResolveLinks(const UEdGraphPin* Pin)
	{
		TSet<const UEdGraphPin*> Visited;
		Visited.Add(Pin);
		TArray<const UEdGraphPin*> Result;
		ResolveLinks(Pin, Visited, Result);
		return Result;
	}

	bool IsExecPin(const UEdGraphPin* Pin)
	{
		return Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
	}

	struct FDropCounts
	{
		int32 Comments = 0;
		int32 PassThrough = 0;
		int32 Disabled = 0;
		int32 Unreachable = 0;
	};

	// Gathers the nodes of a graph and of any collapsed graphs inside it, without comments, reroutes and disabled nodes
	void CollectNodes(const UEdGraph* Graph, TArray<const UEdGraphNode*>& OutNodes, FDropCounts& Drops)
	{
		if (!Graph)
		{
			return;
		}
		for (const UEdGraphNode* Node : Graph->Nodes)
		{
			if (!Node)
			{
				continue;
			}
			if (const UK2Node_Composite* Composite = Cast<UK2Node_Composite>(Node))
			{
				++Drops.PassThrough;
				CollectNodes(Composite->BoundGraph, OutNodes, Drops);
				continue;
			}
			if (Node->IsA<UEdGraphNode_Comment>())
			{
				++Drops.Comments;
				continue;
			}
			if (IsPassThrough(Node))
			{
				++Drops.PassThrough;
				continue;
			}
			if (Node->GetDesiredEnabledState() == ENodeEnabledState::Disabled)
			{
				++Drops.Disabled;
				continue;
			}
			OutNodes.Add(Node);
		}
	}

	// Keeps only the nodes the compiler keeps: exec chains from entry nodes, and the nodes feeding their data inputs
	void RemoveUnreachable(TArray<const UEdGraphNode*>& Nodes, FDropCounts& Drops)
	{
		const TSet<const UEdGraphNode*> Present(Nodes);
		TSet<const UEdGraphNode*> Reachable;
		TArray<const UEdGraphNode*> Stack;

		for (const UEdGraphNode* Node : Nodes)
		{
			bool bHasExecIn = false;
			bool bHasExecOut = false;
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (IsExecPin(Pin))
				{
					(Pin->Direction == EGPD_Input ? bHasExecIn : bHasExecOut) = true;
				}
			}
			if (Node->IsA<UK2Node_Event>() || Node->IsA<UK2Node_FunctionEntry>() || (bHasExecOut && !bHasExecIn))
			{
				Reachable.Add(Node);
				Stack.Add(Node);
			}
		}

		while (Stack.Num() > 0)
		{
			const UEdGraphNode* Node = Stack.Pop(EAllowShrinking::No);
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				// Exec flows forward from the node, data flows backward into it
				const bool bFollow = IsExecPin(Pin) ? Pin->Direction == EGPD_Output : Pin->Direction == EGPD_Input;
				if (!bFollow)
				{
					continue;
				}
				for (const UEdGraphPin* Linked : ResolveLinks(Pin))
				{
					const UEdGraphNode* Other = Linked->GetOwningNode();
					if (Present.Contains(Other) && !Reachable.Contains(Other))
					{
						Reachable.Add(Other);
						Stack.Add(Other);
					}
				}
			}
		}

		const int32 Before = Nodes.Num();
		Nodes.RemoveAll([&Reachable](const UEdGraphNode* Node) { return !Reachable.Contains(Node); });
		Drops.Unreachable += Before - Nodes.Num();
	}

	FString ClassPath(const UClass* Class)
	{
		return Class ? Class->GetAuthoritativeClass()->GetPathName() : FString(TEXT("None"));
	}

	FString NodeIdentity(const UEdGraphNode* Node)
	{
		if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
		{
			if (const UFunction* Function = Call->GetTargetFunction())
			{
				return ClassPath(Function->GetOwnerClass()) + TEXT(":") + Function->GetName();
			}
			return Call->FunctionReference.GetMemberName().ToString();
		}
		if (const UK2Node_CreateDelegate* CreateDelegate = Cast<UK2Node_CreateDelegate>(Node))
		{
			return TEXT("CreateDelegate:") + CreateDelegate->GetFunctionName().ToString();
		}
		if (const UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(Node))
		{
			return CustomEvent->CustomFunctionName.ToString();
		}
		if (const UK2Node_ComponentBoundEvent* BoundEvent = Cast<UK2Node_ComponentBoundEvent>(Node))
		{
			return TEXT("Bound:") + BoundEvent->ComponentPropertyName.ToString() + TEXT(".") + BoundEvent->DelegatePropertyName.ToString();
		}
		if (const UK2Node_Event* Event = Cast<UK2Node_Event>(Node))
		{
			// Override events are named by the class that declares the overridden function
			if (const UFunction* Signature = const_cast<UK2Node_Event*>(Event)->FindEventSignatureFunction())
			{
				while (const UFunction* Overridden = Signature->GetSuperFunction())
				{
					Signature = Overridden;
				}
				return ClassPath(Signature->GetOwnerClass()) + TEXT(":") + Signature->GetName();
			}
			return ClassPath(Event->EventReference.GetMemberParentClass(Event->GetBlueprintClassFromNode())) + TEXT(":") + Event->EventReference.GetMemberName().ToString();
		}
		if (const UK2Node_Variable* Variable = Cast<UK2Node_Variable>(Node))
		{
			const FName Name = Variable->VariableReference.GetMemberName();
			if (Variable->VariableReference.IsLocalScope())
			{
				return TEXT("local:") + Name.ToString();
			}
			return ClassPath(Variable->VariableReference.GetMemberParentClass(Variable->GetBlueprintClassFromNode())) + TEXT(":") + Name.ToString();
		}
		if (const UK2Node_MacroInstance* Macro = Cast<UK2Node_MacroInstance>(Node))
		{
			const UEdGraph* MacroGraph = Macro->GetMacroGraph();
			return MacroGraph ? MacroGraph->GetPathName() : FString(TEXT("None"));
		}
		if (const UK2Node_DynamicCast* DynamicCast = Cast<UK2Node_DynamicCast>(Node))
		{
			return ClassPath(DynamicCast->TargetType);
		}
		if (const UK2Node_StructOperation* StructOperation = Cast<UK2Node_StructOperation>(Node))
		{
			return StructOperation->StructType ? StructOperation->StructType->GetPathName() : FString(TEXT("None"));
		}
		if (Node->IsA<UK2Node_FunctionEntry>() || Node->IsA<UK2Node_FunctionResult>())
		{
			return Node->GetGraph()->GetName();
		}
		return Node->GetNodeTitle(ENodeTitleType::ListView).ToString();
	}

	FString TerminalTypeString(FName Category, FName SubCategory, const UObject* SubCategoryObject)
	{
		FString Result = Category.ToString();
		if (!SubCategory.IsNone())
		{
			Result += TEXT(":") + SubCategory.ToString();
		}
		if (SubCategoryObject)
		{
			Result += TEXT(":") + SubCategoryObject->GetPathName();
		}
		return Result;
	}

	// A stable, unlocalized spelling of a pin type
	FString PinTypeString(const FEdGraphPinType& Type);

	// Compiler-generated functions whose names embed node names or guids that differ in a rebuilt copy
	bool IsGeneratedFunctionName(const FString& Name)
	{
		if (Name.StartsWith(TEXT("ExecuteUbergraph_")) || Name.StartsWith(TEXT("BndEvt__")))
		{
			return true;
		}
		int32 Underscore = INDEX_NONE;
		if (!Name.FindLastChar(TEXT('_'), Underscore) || Name.Len() - Underscore - 1 != 32)
		{
			return false;
		}
		for (int32 Index = Underscore + 1; Index < Name.Len(); ++Index)
		{
			if (!FChar::IsHexDigit(Name[Index]))
			{
				return false;
			}
		}
		return true;
	}

	FString PropertyTypeString(const FProperty* Property)
	{
		FEdGraphPinType Type;
		GetDefault<UEdGraphSchema_K2>()->ConvertPropertyToPinType(Property, Type);
		return PinTypeString(Type);
	}

	FString FunctionSignature(const UFunction* Function)
	{
		TArray<FString> Parts;
		const TPair<EFunctionFlags, const TCHAR*> Flags[] = {
			MakeTuple(FUNC_BlueprintPure, TEXT("pure")), MakeTuple(FUNC_Const, TEXT("const")), MakeTuple(FUNC_Static, TEXT("static")),
			MakeTuple(FUNC_BlueprintEvent, TEXT("event")), MakeTuple(FUNC_Net, TEXT("net")), MakeTuple(FUNC_NetMulticast, TEXT("multicast")),
			MakeTuple(FUNC_NetServer, TEXT("server")), MakeTuple(FUNC_NetClient, TEXT("client")), MakeTuple(FUNC_NetReliable, TEXT("reliable")),
			MakeTuple(FUNC_Protected, TEXT("protected")), MakeTuple(FUNC_Private, TEXT("private")), MakeTuple(FUNC_Delegate, TEXT("delegate")) };
		for (const TPair<EFunctionFlags, const TCHAR*>& Flag : Flags)
		{
			if (Function->HasAnyFunctionFlags(Flag.Key))
			{
				Parts.Add(Flag.Value);
			}
		}
		TArray<FString> Params;
		for (TFieldIterator<FProperty> It(Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
		{
			const TCHAR* Direction = It->HasAnyPropertyFlags(CPF_ReturnParm) ? TEXT("return ")
				: It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ReferenceParm) ? TEXT("out ")
				: It->HasAnyPropertyFlags(CPF_ReferenceParm) ? TEXT("ref ") : TEXT("");
			Params.Add(FString::Printf(TEXT("%s%s:%s"), Direction, *It->GetName(), *PropertyTypeString(*It)));
		}
		return FString::Printf(TEXT("[%s](%s)"), *FString::Join(Parts, TEXT(",")), *FString::Join(Params, TEXT(", ")));
	}

	bool IsComparableProperty(const FProperty* Property)
	{
		return !Property->HasAnyPropertyFlags(CPF_Transient | CPF_DuplicateTransient | CPF_InstancedReference | CPF_Deprecated | CPF_EditorOnly)
			&& !CastField<FMulticastDelegateProperty>(Property) && Property->GetFName() != TEXT("UberGraphFrame")
			&& Property->GetFName() != TEXT("CreationMethod");
	}

	// Compiler generated names (timeline tracks, directions) end in a per-compile GUID
	FString StableName(const FString& Name)
	{
		int32 Underscore = INDEX_NONE;
		return IsGeneratedFunctionName(Name) && Name.FindLastChar(TEXT('_'), Underscore) ? Name.Left(Underscore) + TEXT("_<guid>") : Name;
	}

	// Properties of Object whose values differ from Base (or, without a base, from the class default), as Prefix.Name = Value
	void ExportPropertyDeltas(const UObject* Object, const UObject* Base, const FString& Prefix, const TFunction<FString(const FString&)>& NormalizePath,
		TArray<TSharedPtr<FJsonValue>>& OutValues)
	{
		const UObject* Default = Base ? Base : Object->GetClass()->GetDefaultObject(false);
		for (TFieldIterator<FProperty> It(Object->GetClass()); It; ++It)
		{
			const FProperty* Property = *It;
			if (!IsComparableProperty(Property) || (Default && Default != Object && Default->GetClass()->IsChildOf(Property->GetOwnerClass())
				&& Property->Identical_InContainer(Object, Default, 0, PPF_None)))
			{
				continue;
			}
			// Object values pointing at subobjects are named relative to their owner, which differs between copies
			if (const FObjectPropertyBase* ObjectProperty = CastField<FObjectPropertyBase>(Property))
			{
				const UObject* Value = ObjectProperty->GetObjectPropertyValue_InContainer(Object);
				if (Value && Value->IsIn(Object->GetOutermost()) && Value->GetOuter() != Object->GetOutermost())
				{
					continue;
				}
			}
			FString Text;
			Property->ExportText_InContainer(0, Text, Object, nullptr, nullptr, PPF_None);
			TSharedRef<FJsonObject> Entry = MakeShared<FJsonObject>();
			Entry->SetStringField(TEXT("Name"), Prefix + StableName(Property->GetName()));
			Entry->SetStringField(TEXT("Value"), NormalizePath(Text));
			OutValues.Add(MakeShared<FJsonValueObject>(Entry));
		}
	}

	FString PinTypeString(const FEdGraphPinType& Type)
	{
		const FString Terminal = TerminalTypeString(Type.PinCategory, Type.PinSubCategory, Type.PinSubCategoryObject.Get());
		FString Result;
		switch (Type.ContainerType)
		{
		case EPinContainerType::Array:
			Result = FString::Printf(TEXT("Array<%s>"), *Terminal);
			break;
		case EPinContainerType::Set:
			Result = FString::Printf(TEXT("Set<%s>"), *Terminal);
			break;
		case EPinContainerType::Map:
			Result = FString::Printf(TEXT("Map<%s,%s>"), *Terminal, *TerminalTypeString(Type.PinValueType.TerminalCategory,
				Type.PinValueType.TerminalSubCategory, Type.PinValueType.TerminalSubCategoryObject.Get()));
			break;
		default:
			Result = Terminal;
			break;
		}
		if (Type.bIsReference)
		{
			Result += TEXT("&");
		}
		return Result;
	}

	FString PinDirection(const UEdGraphPin* Pin)
	{
		return Pin->Direction == EGPD_Input ? TEXT("In") : TEXT("Out");
	}

	TSharedRef<FJsonObject> ExportGraph(const FString& Name, const FString& Kind, const TArray<const UEdGraph*>& Pages, const TFunction<FString(const FString&)>& NormalizePath)
	{
		FDropCounts Drops;
		TArray<const UEdGraphNode*> Nodes;
		FString SchemaName;
		for (const UEdGraph* Page : Pages)
		{
			CollectNodes(Page, Nodes, Drops);
			if (SchemaName.IsEmpty() && Page && Page->GetSchema())
			{
				SchemaName = Page->GetSchema()->GetClass()->GetName();
			}
		}
		if (Kind != TEXT("Macro"))
		{
			RemoveUnreachable(Nodes, Drops);
		}

		TMap<const UEdGraphNode*, FString> NodeIds;
		for (int32 Index = 0; Index < Nodes.Num(); ++Index)
		{
			NodeIds.Add(Nodes[Index], FString::Printf(TEXT("N%d"), Index));
		}

		TArray<TSharedPtr<FJsonValue>> NodeValues;
		for (const UEdGraphNode* Node : Nodes)
		{
			TSharedRef<FJsonObject> NodeJson = MakeShared<FJsonObject>();
			NodeJson->SetStringField(TEXT("Id"), NodeIds[Node]);
			NodeJson->SetStringField(TEXT("Class"), Node->GetClass()->GetName());
			NodeJson->SetStringField(TEXT("Identity"), NormalizePath(NodeIdentity(Node)));
			NodeJson->SetStringField(TEXT("Title"), NormalizePath(Node->GetNodeTitle(ENodeTitleType::ListView).ToString()));
			NodeJson->SetArrayField(TEXT("Pos"), { MakeShared<FJsonValueNumber>(Node->NodePosX), MakeShared<FJsonValueNumber>(Node->NodePosY) });
			const FIntPoint Size = EstimateNodeSize(Node);
			NodeJson->SetArrayField(TEXT("Size"), { MakeShared<FJsonValueNumber>(Size.X), MakeShared<FJsonValueNumber>(Size.Y) });

			TArray<TSharedPtr<FJsonValue>> PinValues;
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (!Pin || Pin->bOrphanedPin)
				{
					continue;
				}

				TArray<FString> Links;
				for (const UEdGraphPin* Linked : ResolveLinks(Pin))
				{
					if (const FString* LinkedId = NodeIds.Find(Linked->GetOwningNode()))
					{
						Links.Add(*LinkedId + TEXT(".") + Linked->PinName.ToString());
					}
				}
				Links.Sort();

				const bool bSplit = Pin->SubPins.Num() > 0;
				if (Pin->bHidden && Links.Num() == 0 && !bSplit)
				{
					continue;
				}

				TSharedRef<FJsonObject> PinJson = MakeShared<FJsonObject>();
				PinJson->SetStringField(TEXT("Name"), Pin->PinName.ToString());
				PinJson->SetNumberField(TEXT("Y"), Pin->bHidden ? 0 : EstimatePinOffset(Pin));
				PinJson->SetStringField(TEXT("Dir"), PinDirection(Pin));
				PinJson->SetStringField(TEXT("Type"), NormalizePath(PinTypeString(Pin->PinType)));
				if (Pin->ParentPin)
				{
					PinJson->SetStringField(TEXT("Parent"), Pin->ParentPin->PinName.ToString());
				}
				if (bSplit)
				{
					PinJson->SetBoolField(TEXT("Split"), true);
				}
				if (Pin->Direction == EGPD_Input && Links.Num() == 0 && !bSplit && !IsExecPin(Pin))
				{
					// Value is the effective default, so nodes whose autogenerated defaults differ still compare by what they pass
					const FString Value = NormalizePath(Pin->GetDefaultAsString());
					PinJson->SetStringField(TEXT("Value"), Value);
					if (!Pin->DoesDefaultValueMatchAutogenerated())
					{
						PinJson->SetStringField(TEXT("Default"), Value);
					}
				}
				if (Pin->Direction == EGPD_Output)
				{
					TArray<TSharedPtr<FJsonValue>> Routes;
					CollectKnotRoutes(Pin, {}, NodeIds, Routes);
					if (Routes.Num() > 0)
					{
						PinJson->SetArrayField(TEXT("Via"), Routes);
					}
				}
				if (Links.Num() > 0)
				{
					TArray<TSharedPtr<FJsonValue>> LinkValues;
					for (const FString& Link : Links)
					{
						LinkValues.Add(MakeShared<FJsonValueString>(Link));
					}
					PinJson->SetArrayField(TEXT("Links"), LinkValues);
				}
				PinValues.Add(MakeShared<FJsonValueObject>(PinJson));
			}
			NodeJson->SetArrayField(TEXT("Pins"), PinValues);
			NodeValues.Add(MakeShared<FJsonValueObject>(NodeJson));
		}

		TSharedRef<FJsonObject> DroppedJson = MakeShared<FJsonObject>();
		DroppedJson->SetNumberField(TEXT("Comments"), Drops.Comments);
		DroppedJson->SetNumberField(TEXT("PassThrough"), Drops.PassThrough);
		DroppedJson->SetNumberField(TEXT("Disabled"), Drops.Disabled);
		DroppedJson->SetNumberField(TEXT("Unreachable"), Drops.Unreachable);

		TSharedRef<FJsonObject> GraphJson = MakeShared<FJsonObject>();
		GraphJson->SetStringField(TEXT("Name"), Name);
		GraphJson->SetStringField(TEXT("Kind"), Kind);
		GraphJson->SetStringField(TEXT("Schema"), SchemaName);
		GraphJson->SetNumberField(TEXT("Pages"), Pages.Num());
		GraphJson->SetObjectField(TEXT("Dropped"), DroppedJson);
		GraphJson->SetArrayField(TEXT("Nodes"), NodeValues);
		return GraphJson;
	}

	FString FunctionGraphKind(const UEdGraph* Graph)
	{
		const UEdGraphSchema* Schema = Graph->GetSchema();
		if (Schema && Schema->GetClass()->GetName().StartsWith(TEXT("Animation")))
		{
			return TEXT("Anim");
		}
		return TEXT("Function");
	}
}

TSharedRef<FJsonObject> ExportSnapshot(const UBlueprint* Blueprint)
{
	TSharedRef<FJsonObject> Root = MakeShared<FJsonObject>();
	Root->SetNumberField(TEXT("Format"), SnapshotFormatVersion);
	if (!Blueprint)
	{
		return Root;
	}

	// References to the blueprint itself differ between the source and a rebuilt copy, so they become $Self
	TArray<FString> SelfPaths;
	if (Blueprint->GeneratedClass)
	{
		SelfPaths.Add(Blueprint->GeneratedClass->GetPathName());
	}
	if (Blueprint->SkeletonGeneratedClass)
	{
		SelfPaths.Add(Blueprint->SkeletonGeneratedClass->GetPathName());
	}
	SelfPaths.Add(Blueprint->GetPathName());
	SelfPaths.Add(Blueprint->GetOutermost()->GetName());
	const TFunction<FString(const FString&)> NormalizePath = [SelfPaths](const FString& Text)
	{
		FString Result = Text;
		for (const FString& SelfPath : SelfPaths)
		{
			Result.ReplaceInline(*SelfPath, TEXT("$Self"), ESearchCase::CaseSensitive);
		}
		return Result;
	};

	Root->SetStringField(TEXT("Blueprint"), Blueprint->GetPathName());
	Root->SetStringField(TEXT("GeneratedClass"), Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetPathName() : FString());
	Root->SetStringField(TEXT("BlueprintClass"), Blueprint->GetClass()->GetName());
	Root->SetStringField(TEXT("ParentClass"), ClassPath(Blueprint->ParentClass));

	TArray<TSharedPtr<FJsonValue>> Interfaces;
	for (const FBPInterfaceDescription& Interface : Blueprint->ImplementedInterfaces)
	{
		Interfaces.Add(MakeShared<FJsonValueString>(ClassPath(Interface.Interface)));
	}
	Root->SetArrayField(TEXT("Interfaces"), Interfaces);

	TArray<TSharedPtr<FJsonValue>> Variables;
	for (const FBPVariableDescription& Variable : Blueprint->NewVariables)
	{
		TSharedRef<FJsonObject> VariableJson = MakeShared<FJsonObject>();
		VariableJson->SetStringField(TEXT("Name"), Variable.VarName.ToString());
		VariableJson->SetStringField(TEXT("Type"), NormalizePath(PinTypeString(Variable.VarType)));
		Variables.Add(MakeShared<FJsonValueObject>(VariableJson));
	}
	Root->SetArrayField(TEXT("Variables"), Variables);

	TArray<TSharedPtr<FJsonValue>> Components;
	TArray<TSharedPtr<FJsonValue>> ComponentDefaults;
	if (Blueprint->SimpleConstructionScript)
	{
		for (const USCS_Node* SCSNode : Blueprint->SimpleConstructionScript->GetAllNodes())
		{
			if (!SCSNode)
			{
				continue;
			}
			TSharedRef<FJsonObject> ComponentJson = MakeShared<FJsonObject>();
			ComponentJson->SetStringField(TEXT("Name"), SCSNode->GetVariableName().ToString());
			ComponentJson->SetStringField(TEXT("Class"), ClassPath(SCSNode->ComponentClass));
			const USCS_Node* ParentNode = Blueprint->SimpleConstructionScript->FindParentNode(const_cast<USCS_Node*>(SCSNode));
			const FName ParentName = ParentNode ? ParentNode->GetVariableName() : SCSNode->ParentComponentOrVariableName;
			ComponentJson->SetStringField(TEXT("Parent"), ParentName.ToString());
			Components.Add(MakeShared<FJsonValueObject>(ComponentJson));
			if (SCSNode->ComponentTemplate)
			{
				ExportPropertyDeltas(SCSNode->ComponentTemplate, nullptr, SCSNode->GetVariableName().ToString() + TEXT("."), NormalizePath, ComponentDefaults);
			}
		}
	}
	Root->SetArrayField(TEXT("Components"), Components);
	Root->SetArrayField(TEXT("ComponentDefaults"), ComponentDefaults);

	// Overrides of components inherited from a parent blueprint
	TArray<TSharedPtr<FJsonValue>> InheritedComponents;
	if (UInheritableComponentHandler* Handler = const_cast<UBlueprint*>(Blueprint)->GetInheritableComponentHandler(false))
	{
		TArray<UActorComponent*> Templates;
		Handler->GetAllTemplates(Templates);
		for (UActorComponent* Template : Templates)
		{
			const FComponentKey Key = Handler->FindKey(Template);
			ExportPropertyDeltas(Template, Template->GetArchetype(), Key.GetSCSVariableName().ToString() + TEXT("."), NormalizePath, InheritedComponents);
		}
	}
	Root->SetArrayField(TEXT("InheritedComponents"), InheritedComponents);

	// Generated class: functions and the defaults that differ from the parent class
	TArray<TSharedPtr<FJsonValue>> Functions;
	TArray<TSharedPtr<FJsonValue>> ClassDefaults;
	if (const UClass* Class = Blueprint->GeneratedClass)
	{
		for (TFieldIterator<UFunction> It(Class, EFieldIteratorFlags::ExcludeSuper); It; ++It)
		{
			if (IsGeneratedFunctionName(It->GetName()))
			{
				continue;
			}
			TSharedRef<FJsonObject> FunctionJson = MakeShared<FJsonObject>();
			FunctionJson->SetStringField(TEXT("Name"), It->GetName());
			FunctionJson->SetStringField(TEXT("Signature"), NormalizePath(FunctionSignature(*It)));
			Functions.Add(MakeShared<FJsonValueObject>(FunctionJson));
		}
		UObject* CDO = Class->GetDefaultObject(false);
		UObject* SuperCDO = Class->GetSuperClass() ? Class->GetSuperClass()->GetDefaultObject(false) : nullptr;
		if (CDO)
		{
			ExportPropertyDeltas(CDO, SuperCDO, FString(), NormalizePath, ClassDefaults);
			// Native components are default subobjects; a child changes them on its own CDO's subobjects
			TArray<UObject*> Subobjects;
			CDO->GetDefaultSubobjects(Subobjects);
			for (const UObject* Subobject : Subobjects)
			{
				const UObject* SuperSubobject = SuperCDO ? SuperCDO->GetDefaultSubobjectByName(Subobject->GetFName()) : nullptr;
				ExportPropertyDeltas(Subobject, SuperSubobject, Subobject->GetName() + TEXT("."), NormalizePath, ClassDefaults);
			}
		}
	}
	Root->SetArrayField(TEXT("Functions"), Functions);
	Root->SetArrayField(TEXT("ClassDefaults"), ClassDefaults);

	// The compiler merges every event graph page into one ubergraph, so the pages are exported as one graph
	TArray<TSharedPtr<FJsonValue>> Graphs;
	TArray<const UEdGraph*> UbergraphPages;
	for (const UEdGraph* Page : Blueprint->UbergraphPages)
	{
		UbergraphPages.Add(Page);
	}
	Graphs.Add(MakeShared<FJsonValueObject>(ExportGraph(TEXT("EventGraph"), TEXT("Ubergraph"), UbergraphPages, NormalizePath)));

	for (const UEdGraph* Graph : Blueprint->FunctionGraphs)
	{
		if (Graph)
		{
			Graphs.Add(MakeShared<FJsonValueObject>(ExportGraph(Graph->GetName(), FunctionGraphKind(Graph), { Graph }, NormalizePath)));
		}
	}
	for (const FBPInterfaceDescription& Interface : Blueprint->ImplementedInterfaces)
	{
		for (const UEdGraph* Graph : Interface.Graphs)
		{
			if (Graph)
			{
				Graphs.Add(MakeShared<FJsonValueObject>(ExportGraph(Graph->GetName(), TEXT("Function"), { Graph }, NormalizePath)));
			}
		}
	}
	for (const UEdGraph* Graph : Blueprint->MacroGraphs)
	{
		if (Graph)
		{
			Graphs.Add(MakeShared<FJsonValueObject>(ExportGraph(Graph->GetName(), TEXT("Macro"), { Graph }, NormalizePath)));
		}
	}
	Root->SetArrayField(TEXT("Graphs"), Graphs);

	return Root;
}
}
