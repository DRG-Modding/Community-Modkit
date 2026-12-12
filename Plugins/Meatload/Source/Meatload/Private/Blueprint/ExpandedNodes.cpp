// Folds compiler node expansions in rebuilt graphs back into the editor nodes that produce them

#include "Blueprint/ExpandedNodes.h"
#include "MeatloadCompat.h"

#include "Blueprint/WidgetBlueprintLibrary.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "GameFramework/Actor.h"
#include "K2Node_AddComponent.h"
#include "K2Node_AddComponentByClass.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CastByteToEnum.h"
#include "K2Node_CommutativeAssociativeBinaryOperator.h"
#include "K2Node_EnumEquality.h"
#include "K2Node_EnumInequality.h"
#include "K2Node_FormatText.h"
#include "K2Node_GenericCreateObject.h"
#include "K2Node_GetEnumeratorName.h"
#include "K2Node_GetEnumeratorNameAsString.h"
#include "K2Node_GetSubsystem.h"
#include "K2Node_MakeArray.h"
#include "K2Node_MakeStruct.h"
#include "K2Node_Self.h"
#include "K2Node_SpawnActorFromClass.h"
#include "Kismet/GameplayStatics.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet/KismetMathLibrary.h"
#include "Kismet/KismetNodeHelperLibrary.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet/KismetTextLibrary.h"
#include "Subsystems/EditorSubsystemBlueprintLibrary.h"
#include "Subsystems/SubsystemBlueprintLibrary.h"

namespace UE::Meatload
{
namespace
{
	const UFunction* GetCalledFunction(const UEdGraphNode* Node)
	{
		const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node);
		return Call ? Call->GetTargetFunction() : nullptr;
	}

	bool IsCallTo(const UEdGraphNode* Node, const UClass* Owner, FName Name)
	{
		const UFunction* Function = GetCalledFunction(Node);
		return Function && Function->GetFName() == Name && Function->GetOwnerClass()->IsChildOf(Owner);
	}

	// Where a construct call's pins go on the folded node
	struct FConstructFold
	{
		UClass* NodeClass = nullptr;
		FName ClassParam;
		TArray<TPair<FName, FName>> PinMap;
		const UClass* FinishOwner = nullptr;
		FName FinishName;
		bool bFinishRequired = false;
		// Finish returns the object (SpawnActor), so the call's result may only feed setters and finish
		bool bResultFromFinish = false;
	};

	struct FFolder
	{
		UEdGraph* Graph;
		TArray<UEdGraphNode*>& Nodes;
		TArray<FString>& Warnings;
		const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
		TSet<UEdGraphNode*> Removed;

		void Warn(const FString& Message)
		{
			Warnings.Add(FString::Printf(TEXT("%s: %s"), *Graph->GetName(), *Message));
		}

		// Same order as the palette spawner: some nodes look up pins in PostPlacedNewNode
		template<typename NodeType>
		NodeType* Spawn(UClass* NodeClass, const UEdGraphNode* Near, TFunctionRef<void(NodeType*)> Init = [](NodeType*) {})
		{
			NodeType* Node = NewObject<NodeType>(Graph, NodeClass, NAME_None, RF_Transactional);
			Init(Node);
			Node->CreateNewGuid();
			Node->AllocateDefaultPins();
			Node->PostPlacedNewNode();
			Node->NodePosX = Near->NodePosX;
			Node->NodePosY = Near->NodePosY;
			Graph->AddNode(Node, false, false);
			Nodes.Add(Node);
			return Node;
		}

		void Discard(UEdGraphNode* Node)
		{
			Node->BreakAllNodeLinks();
			Graph->RemoveNode(Node);
			Nodes.Remove(Node);
			Removed.Add(Node);
		}

		// Removes a node, then any pure node that only fed it
		void Remove(UEdGraphNode* Node)
		{
			TArray<UEdGraphNode*> Sources;
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				for (const UEdGraphPin* Linked : Pin->Direction == EGPD_Input ? Pin->LinkedTo : TArray<UEdGraphPin*>())
				{
					Sources.AddUnique(Linked->GetOwningNode());
				}
			}
			Discard(Node);
			for (UEdGraphNode* Source : Sources)
			{
				RemoveIfOrphanPure(Source);
			}
		}

		void RemoveIfOrphanPure(UEdGraphNode* Node)
		{
			if (Removed.Contains(Node) || !Nodes.Contains(Node))
			{
				return;
			}
			for (const UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec || (Pin->Direction == EGPD_Output && Pin->LinkedTo.Num() > 0))
				{
					return;
				}
			}
			Remove(Node);
		}

		// Moves From's links to To, or its default value when it has none
		void Transfer(UEdGraphPin* From, UEdGraphPin* To)
		{
			if (!From || !To)
			{
				return;
			}
			if (From->LinkedTo.Num() == 0)
			{
				if (To->Direction == EGPD_Input && (!From->DefaultValue.IsEmpty() || From->DefaultObject || !From->DefaultTextValue.IsEmpty()))
				{
					To->DefaultValue = From->DefaultValue;
					To->DefaultObject = From->DefaultObject;
					To->DefaultTextValue = From->DefaultTextValue;
				}
				return;
			}
			for (UEdGraphPin* Other : TArray<UEdGraphPin*>(From->LinkedTo))
			{
				From->BreakLinkTo(Other);
				if (!Schema->TryCreateConnection(To, Other))
				{
					Warn(FString::Printf(TEXT("could not move link %s to %s.%s"), *Other->PinName.ToString(), *To->GetOwningNode()->GetName(), *To->PinName.ToString()));
				}
			}
		}

		static UEdGraphNode* NextInChain(UEdGraphNode* Node)
		{
			UK2Node* K2Node = Cast<UK2Node>(Node);
			UEdGraphPin* Then = K2Node ? UE::MeatloadCompat::GetThenPin(K2Node) : nullptr;
			if (!Then || Then->LinkedTo.Num() != 1)
			{
				return nullptr;
			}
			UEdGraphPin* NextExec = Then->LinkedTo[0];
			// Another path joining here means the chain is not one expansion
			return NextExec->LinkedTo.Num() == 1 ? NextExec->GetOwningNode() : nullptr;
		}

		// KismetSystemLibrary Set<Type>PropertyByName(Object, PropertyName, Value) on Object
		static FName GetSetterProperty(const UEdGraphNode* Node, const UEdGraphPin* Object)
		{
			const UFunction* Function = GetCalledFunction(Node);
			if (!Function || !Function->GetOwnerClass()->IsChildOf<UKismetSystemLibrary>())
			{
				return NAME_None;
			}
			const FString Name = Function->GetName();
			const UEdGraphPin* Target = Node->FindPin(TEXT("Object"), EGPD_Input);
			const UEdGraphPin* Property = Node->FindPin(TEXT("PropertyName"), EGPD_Input);
			if (!Name.StartsWith(TEXT("Set")) || !Name.EndsWith(TEXT("PropertyByName")) || !Target || !Property
				|| Target->LinkedTo.Num() != 1 || Target->LinkedTo[0] != Object || Property->LinkedTo.Num() > 0)
			{
				return NAME_None;
			}
			return FName(*Property->DefaultValue);
		}

		// Creating call, setters on its result and an optional finishing call become one node
		bool FoldConstruct(UK2Node_CallFunction* Call, const FConstructFold& Fold)
		{
			UEdGraphPin* Object = Call->GetReturnValuePin();
			UEdGraphPin* ClassSource = Call->FindPin(Fold.ClassParam, EGPD_Input);
			if (!Object || !ClassSource || !Fold.NodeClass)
			{
				return false;
			}
			TArray<TPair<UEdGraphNode*, FName>> Setters;
			UEdGraphNode* Last = Call;
			UEdGraphNode* Next = NextInChain(Call);
			for (FName Property; Next && !(Property = GetSetterProperty(Next, Object)).IsNone(); Next = NextInChain(Next))
			{
				Setters.Emplace(Next, Property);
				Last = Next;
			}
			UK2Node_CallFunction* Finish = nullptr;
			if (!Fold.FinishName.IsNone() && Next && IsCallTo(Next, Fold.FinishOwner, Fold.FinishName))
			{
				for (const UEdGraphPin* Pin : Next->Pins)
				{
					if (Pin->Direction == EGPD_Input && Pin->LinkedTo.Contains(Object))
					{
						Finish = CastChecked<UK2Node_CallFunction>(Next);
					}
				}
			}
			if (Fold.bFinishRequired && !Finish)
			{
				return false;
			}
			if (Fold.bResultFromFinish)
			{
				for (const UEdGraphPin* Linked : Object->LinkedTo)
				{
					const UEdGraphNode* User = Linked->GetOwningNode();
					if (User != Finish && !Setters.ContainsByPredicate([User](const TPair<UEdGraphNode*, FName>& Setter) { return Setter.Key == User; }))
					{
						return false;
					}
				}
			}

			UK2Node_ConstructObjectFromClass* Node = Spawn<UK2Node_ConstructObjectFromClass>(Fold.NodeClass, Call);
			// The class decides the node's exposed property pins, so set it before anything else
			UEdGraphPin* ClassPin = Node->GetClassPin();
			if (ClassSource->LinkedTo.Num() == 1)
			{
				Schema->TryCreateConnection(ClassSource->LinkedTo[0], ClassPin);
			}
			else if (ClassSource->DefaultObject)
			{
				Schema->TrySetDefaultObject(*ClassPin, ClassSource->DefaultObject, false);
			}
			for (const TPair<UEdGraphNode*, FName>& Setter : Setters)
			{
				if (!Node->FindPin(Setter.Value, EGPD_Input))
				{
					Warn(FString::Printf(TEXT("%s has no pin for '%s'"), *Node->GetName(), *Setter.Value.ToString()));
					Discard(Node);
					return false;
				}
			}

			Transfer(Call->GetExecPin(), Node->GetExecPin());
			for (const TPair<FName, FName>& Pair : Fold.PinMap)
			{
				Transfer(Call->FindPin(Pair.Key, EGPD_Input), Node->FindPin(Pair.Value, EGPD_Input));
			}
			for (const TPair<UEdGraphNode*, FName>& Setter : Setters)
			{
				Transfer(Setter.Key->FindPin(TEXT("Value"), EGPD_Input), Node->FindPin(Setter.Value, EGPD_Input));
			}
			UK2Node* Tail = Finish ? Finish : CastChecked<UK2Node>(Last);
			Transfer(UE::MeatloadCompat::GetThenPin(Tail), UE::MeatloadCompat::GetThenPin(Node));
			if (Finish && Fold.bResultFromFinish)
			{
				Transfer(Finish->GetReturnValuePin(), Node->GetResultPin());
			}
			for (const TPair<UEdGraphNode*, FName>& Setter : Setters)
			{
				Remove(Setter.Key);
			}
			if (Finish)
			{
				Remove(Finish);
			}
			Transfer(Object, Node->GetResultPin());
			Remove(Call);
			return true;
		}

		// Format(Pattern, MakeArray(MakeStruct FormatArgumentData...)): conversions the node adds per argument type are dropped
		bool FoldFormatText(UK2Node_CallFunction* Call)
		{
			UEdGraphPin* Pattern = Call->FindPin(TEXT("InPattern"), EGPD_Input);
			UEdGraphPin* Args = Call->FindPin(TEXT("InArgs"), EGPD_Input);
			if (!Pattern || !Args || Pattern->LinkedTo.Num() > 0 || Args->LinkedTo.Num() != 1 || Args->LinkedTo[0]->LinkedTo.Num() != 1)
			{
				return false;
			}
			UK2Node_MakeArray* MakeArray = Cast<UK2Node_MakeArray>(Args->LinkedTo[0]->GetOwningNode());
			if (!MakeArray)
			{
				return false;
			}
			TArray<TPair<FString, UEdGraphPin*>> Arguments;
			for (const UEdGraphPin* Element : MakeArray->Pins)
			{
				if (Element->Direction != EGPD_Input)
				{
					continue;
				}
				const UK2Node_MakeStruct* Make = Element->LinkedTo.Num() == 1 ? Cast<UK2Node_MakeStruct>(Element->LinkedTo[0]->GetOwningNode()) : nullptr;
				const UEdGraphPin* NamePin = Make ? Make->FindPin(TEXT("ArgumentName"), EGPD_Input) : nullptr;
				if (!Make || !Make->StructType || Make->StructType->GetFName() != TEXT("FormatArgumentData") || !NamePin || NamePin->LinkedTo.Num() > 0)
				{
					return false;
				}
				UEdGraphPin* Source = nullptr;
				for (const TCHAR* ValueName : { TEXT("ArgumentValue"), TEXT("ArgumentValueInt"), TEXT("ArgumentValueFloat"), TEXT("ArgumentValueDouble"), TEXT("ArgumentValueGender") })
				{
					const UEdGraphPin* ValuePin = Make->FindPin(ValueName, EGPD_Input);
					if (ValuePin && ValuePin->LinkedTo.Num() == 1)
					{
						Source = ValuePin->LinkedTo[0];
						break;
					}
				}
				static const FName Conversions[] = {
					GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, Conv_IntToInt64),
#if MEATLOAD_UE5
					GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, Conv_ByteToInt64),
#endif
					GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Conv_BoolToText), GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Conv_NameToText),
					GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Conv_StringToText), GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Conv_ObjectToText) };
				const UFunction* Converter = Source && Source->LinkedTo.Num() == 1 ? GetCalledFunction(Source->GetOwningNode()) : nullptr;
				if (Converter && MakeArrayView(Conversions).Contains(Converter->GetFName()))
				{
					for (const UEdGraphPin* Input : Source->GetOwningNode()->Pins)
					{
						if (Input->Direction == EGPD_Input && !Input->bHidden && Input->LinkedTo.Num() == 1)
						{
							Source = Input->LinkedTo[0];
							break;
						}
					}
				}
				Arguments.Emplace(NamePin->DefaultValue, Source);
			}

			UK2Node_FormatText* Node = Spawn<UK2Node_FormatText>(UK2Node_FormatText::StaticClass(), Call);
			Schema->TrySetDefaultText(*Node->GetFormatPin(), Pattern->DefaultTextValue, false);
			for (const TPair<FString, UEdGraphPin*>& Argument : Arguments)
			{
				UEdGraphPin* ArgumentPin = Node->FindPin(Argument.Key, EGPD_Input);
				if (!ArgumentPin)
				{
					Warn(FString::Printf(TEXT("format text has no argument '%s'"), *Argument.Key));
				}
				else if (Argument.Value)
				{
					Schema->TryCreateConnection(Argument.Value, ArgumentPin);
				}
			}
			Transfer(Call->GetReturnValuePin(), Node->FindPin(TEXT("Result"), EGPD_Output));
			Remove(Call);
			return true;
		}

		// EqualEqual/NotEqual_ByteByte on an enum value are the enum (in)equality nodes
		bool FoldEnumCompare(UK2Node_CallFunction* Call, bool bEqual)
		{
			UEdGraphPin* A = Call->FindPin(TEXT("A"), EGPD_Input);
			UEdGraphPin* B = Call->FindPin(TEXT("B"), EGPD_Input);
			UEdGraphPin* Source = A && A->LinkedTo.Num() == 1 ? A->LinkedTo[0] : nullptr;
			UEnum* Enum = Source ? Cast<UEnum>(Source->PinType.PinSubCategoryObject.Get()) : nullptr;
			if (!Enum || !B)
			{
				return false;
			}
			UK2Node_EnumEquality* Node = Spawn<UK2Node_EnumEquality>(bEqual ? UK2Node_EnumEquality::StaticClass() : UK2Node_EnumInequality::StaticClass(), Call);
			Schema->TryCreateConnection(Source, Node->GetInput1Pin());
			if (B->LinkedTo.Num() == 1)
			{
				Schema->TryCreateConnection(B->LinkedTo[0], Node->GetInput2Pin());
			}
			else
			{
				Node->GetInput2Pin()->DefaultValue = Enum->GetNameStringByValue(FCString::Atoi64(*B->DefaultValue));
			}
			Transfer(Call->GetReturnValuePin(), Node->GetReturnValuePin());
			Remove(Call);
			return true;
		}

		// Commutative operators with extra pins compile to left-nested calls: f(f(A, B), C)
		bool FoldOperatorChain(UK2Node_CommutativeAssociativeBinaryOperator* Outer)
		{
			UEdGraphPin* First = Outer->GetInputPin(0);
			UEdGraphPin* Second = Outer->GetInputPin(1);
			if (!First || !Second || Outer->GetInputPin(2) || First->LinkedTo.Num() != 1)
			{
				return false;
			}
			UK2Node_CommutativeAssociativeBinaryOperator* Inner = Cast<UK2Node_CommutativeAssociativeBinaryOperator>(First->LinkedTo[0]->GetOwningNode());
			if (!Inner || Inner->GetClass() != Outer->GetClass() || Inner->GetTargetFunction() != Outer->GetTargetFunction()
				|| First->LinkedTo[0] != Inner->FindOutPin() || Inner->FindOutPin()->LinkedTo.Num() != 1)
			{
				return false;
			}
			Inner->AddInputPin();
			int32 Count = 0;
			while (Inner->GetInputPin(Count))
			{
				++Count;
			}
			Transfer(Second, Inner->GetInputPin(Count - 1));
			First->BreakAllPinLinks();
			Transfer(Outer->FindOutPin(), Inner->FindOutPin());
			Discard(Outer);
			return true;
		}

		// GetEnumeratorName / GetEnumeratorUserFriendlyName(Enum, Value) are the enum to name / string nodes
		bool FoldEnumName(UK2Node_CallFunction* Call, UClass* NodeClass)
		{
			UEdGraphPin* Value = Call->FindPin(TEXT("EnumeratorValue"), EGPD_Input);
			if (!Value || Value->LinkedTo.Num() != 1)
			{
				return false;
			}
			UK2Node_GetEnumeratorName* Node = Spawn<UK2Node_GetEnumeratorName>(NodeClass, Call);
			Schema->TryCreateConnection(Value->LinkedTo[0], Node->FindPin(TEXT("Enumerator"), EGPD_Input));
			Transfer(Call->GetReturnValuePin(), Node->FindPin(UEdGraphSchema_K2::PN_ReturnValue, EGPD_Output));
			Remove(Call);
			return true;
		}

		// AddComponent(TemplateName, ...), with FinishAddComponent right after when deferred, is an Add Component node for a template in the blueprint
		bool FoldAddComponent(UK2Node_CallFunction* Call)
		{
			UEdGraphPin* NamePin = Call->FindPin(TEXT("TemplateName"), EGPD_Input);
			const UBlueprint* Blueprint = FBlueprintEditorUtils::FindBlueprintForGraph(Graph);
			UActorComponent* Template = NamePin && NamePin->LinkedTo.Num() == 0 && Blueprint ? Blueprint->FindTemplateByName(FName(*NamePin->DefaultValue)) : nullptr;
			if (!Template)
			{
				return false;
			}
			UEdGraphPin* Result = Call->GetReturnValuePin();
			UK2Node_CallFunction* Finish = Cast<UK2Node_CallFunction>(NextInChain(Call));
			if (Finish && !(IsCallTo(Finish, AActor::StaticClass(), GET_FUNCTION_NAME_CHECKED(AActor, FinishAddComponent))
				&& Result && Finish->FindPin(TEXT("Component"), EGPD_Input) && Result->LinkedTo.Contains(Finish->FindPin(TEXT("Component"), EGPD_Input))))
			{
				Finish = nullptr;
			}
			UClass* TemplateClass = Template->GetClass();
			UK2Node_AddComponent* Node = Spawn<UK2Node_AddComponent>(UK2Node_AddComponent::StaticClass(), Call, [TemplateClass](UK2Node_AddComponent* N)
			{
				N->FunctionReference.SetFromField<UFunction>(AActor::StaticClass()->FindFunctionByName(UK2Node_AddComponent::GetAddComponentFunctionName()), true);
				N->TemplateType = TemplateClass;
			});
			Node->GetTemplateNamePinChecked()->DefaultValue = Template->GetName();
			Node->ReconstructNode();

			UK2Node_CallFunction* Last = Finish ? Finish : Call;
			if (Finish)
			{
				Finish->FindPin(TEXT("Component"), EGPD_Input)->BreakAllPinLinks();
			}
			Transfer(Call->GetExecPin(), Node->GetExecPin());
			Transfer(UE::MeatloadCompat::GetThenPin(Last), UE::MeatloadCompat::GetThenPin(Node));
			Transfer(Result, Node->GetReturnValuePin());
			// The node supplies the template's transform itself unless something is wired in
			for (const FName PinName : { FName(TEXT("bManualAttachment")), FName(TEXT("RelativeTransform")) })
			{
				UEdGraphPin* Source = Last->FindPin(PinName, EGPD_Input);
				if (Source && Source->LinkedTo.Num() == 1 && !Source->LinkedTo[0]->GetOwningNode()->IsA<UK2Node_Self>())
				{
					Transfer(Source, Node->FindPin(PinName, EGPD_Input));
				}
			}
			UEdGraphPin* Self = Call->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input);
			if (Self && Self->LinkedTo.Num() == 1 && !Self->LinkedTo[0]->GetOwningNode()->IsA<UK2Node_Self>())
			{
				Transfer(Self, Node->FindPin(UEdGraphSchema_K2::PN_Self, EGPD_Input));
			}
			if (Finish)
			{
				Remove(Finish);
			}
			Remove(Call);
			return true;
		}

		// USubsystemBlueprintLibrary::Get*Subsystem(Context, Class) is a subsystem getter node typed to the class
		bool FoldSubsystem(UK2Node_CallFunction* Call, const TCHAR* NodeClassPath, FName ContextParam)
		{
			UClass* NodeClass = FindObject<UClass>(nullptr, NodeClassPath);
			UEdGraphPin* ClassPin = Call->FindPin(TEXT("Class"), EGPD_Input);
			if (!NodeClass || !ClassPin)
			{
				return false;
			}
			UClass* SubsystemClass = (ClassPin->LinkedTo.Num() == 0) ? Cast<UClass>(ClassPin->DefaultObject) : nullptr;
			if (ClassPin->LinkedTo.Num() == 0 && !SubsystemClass)
			{
				return false;
			}
			UK2Node_GetSubsystem* Node = Spawn<UK2Node_GetSubsystem>(NodeClass, Call, [SubsystemClass](UK2Node_GetSubsystem* N)
			{
				N->Initialize(SubsystemClass);
			});
			if (!SubsystemClass)
			{
				Transfer(ClassPin, Node->GetClassPin());
			}
			if (UEdGraphPin* Context = ContextParam.IsNone() ? nullptr : Call->FindPin(ContextParam, EGPD_Input))
			{
				UEdGraphPin* NodeContext = ContextParam == TEXT("PlayerController") ? Node->FindPin(TEXT("PlayerController"), EGPD_Input) : Node->GetWorldContextPin();
				if (NodeContext && Context->LinkedTo.Num() == 1 && !Context->LinkedTo[0]->GetOwningNode()->IsA<UK2Node_Self>())
				{
					Transfer(Context, NodeContext);
				}
			}
			Transfer(Call->GetReturnValuePin(), Node->GetResultPin());
			Remove(Call);
			return true;
		}

		// GetValidValue(Enum, Byte) is the safe Byte to Enum cast
		bool FoldByteToEnum(UK2Node_CallFunction* Call)
		{
			UEdGraphPin* EnumPin = Call->FindPin(TEXT("Enum"), EGPD_Input);
			UEdGraphPin* Value = Call->FindPin(TEXT("EnumeratorValue"), EGPD_Input);
			UEnum* Enum = EnumPin && EnumPin->LinkedTo.Num() == 0 ? Cast<UEnum>(EnumPin->DefaultObject) : nullptr;
			if (!Enum || !Value || Value->LinkedTo.Num() != 1)
			{
				return false;
			}
			UK2Node_CastByteToEnum* Node = Spawn<UK2Node_CastByteToEnum>(UK2Node_CastByteToEnum::StaticClass(), Call, [Enum](UK2Node_CastByteToEnum* N)
			{
				N->Enum = Enum;
				N->bSafe = true;
			});
			Schema->TryCreateConnection(Value->LinkedTo[0], Node->FindPin(TEXT("Byte"), EGPD_Input));
			// The node expands to GetValidValue feeding a cast of the same enum, unsafe in bytecode or an autocast after linking
			UEdGraphPin* Result = Call->GetReturnValuePin();
			UK2Node_CastByteToEnum* Expanded = Result && Result->LinkedTo.Num() == 1 ? Cast<UK2Node_CastByteToEnum>(Result->LinkedTo[0]->GetOwningNode()) : nullptr;
			if (Expanded && Expanded->Enum == Enum)
			{
				Result = Expanded->FindPin(UEdGraphSchema_K2::PN_ReturnValue, EGPD_Output);
			}
			Transfer(Result, Node->FindPin(UEdGraphSchema_K2::PN_ReturnValue, EGPD_Output));
			if (Expanded && Result != Call->GetReturnValuePin())
			{
				Discard(Expanded);
			}
			Remove(Call);
			return true;
		}
	};
}

int32 FoldExpandedNodes(UEdGraph* Graph, TArray<UEdGraphNode*>& Nodes, TArray<FString>& OutWarnings)
{
	FFolder Folder{ Graph, Nodes, OutWarnings };

	FConstructFold SpawnActor;
	SpawnActor.NodeClass = UK2Node_SpawnActorFromClass::StaticClass();
	SpawnActor.ClassParam = TEXT("ActorClass");
	SpawnActor.PinMap = { { TEXT("SpawnTransform"), TEXT("SpawnTransform") }, { TEXT("CollisionHandlingOverride"), TEXT("CollisionHandlingOverride") },
		{ TEXT("Owner"), TEXT("Owner") }, { TEXT("TransformScaleMethod"), TEXT("TransformScaleMethod") } };
	SpawnActor.FinishOwner = UGameplayStatics::StaticClass();
	SpawnActor.FinishName = GET_FUNCTION_NAME_CHECKED(UGameplayStatics, FinishSpawningActor);
	SpawnActor.bFinishRequired = true;
	SpawnActor.bResultFromFinish = true;

	FConstructFold CreateWidget;
	CreateWidget.NodeClass = FindObject<UClass>(nullptr, TEXT("/Script/UMGEditor.K2Node_CreateWidget"));
	CreateWidget.ClassParam = TEXT("WidgetType");
	CreateWidget.PinMap = { { TEXT("OwningPlayer"), TEXT("OwningPlayer") } };

	FConstructFold CreateObject;
	CreateObject.NodeClass = UK2Node_GenericCreateObject::StaticClass();
	CreateObject.ClassParam = TEXT("ObjectClass");
	CreateObject.PinMap = { { TEXT("Outer"), TEXT("Outer") } };

	FConstructFold AddComponent;
	AddComponent.NodeClass = UK2Node_AddComponentByClass::StaticClass();
	AddComponent.ClassParam = TEXT("Class");
	AddComponent.PinMap = { { UEdGraphSchema_K2::PN_Self, UEdGraphSchema_K2::PN_Self }, { TEXT("bManualAttachment"), TEXT("bManualAttachment") },
		{ TEXT("RelativeTransform"), TEXT("RelativeTransform") } };
	AddComponent.FinishOwner = AActor::StaticClass();
	AddComponent.FinishName = GET_FUNCTION_NAME_CHECKED(AActor, FinishAddComponent);

	int32 Folds = 0;
	for (UEdGraphNode* Node : TArray<UEdGraphNode*>(Nodes))
	{
		UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node);
		const UFunction* Function = Call && !Folder.Removed.Contains(Node) ? Call->GetTargetFunction() : nullptr;
		if (!Function)
		{
			continue;
		}
		const FName Name = Function->GetFName();
		const UClass* Owner = Function->GetOwnerClass();
		bool bFolded = false;
		if (Owner->IsChildOf<UGameplayStatics>() && Name == GET_FUNCTION_NAME_CHECKED(UGameplayStatics, BeginDeferredActorSpawnFromClass))
		{
			bFolded = Folder.FoldConstruct(Call, SpawnActor);
		}
		else if (Owner->IsChildOf<UGameplayStatics>() && Name == GET_FUNCTION_NAME_CHECKED(UGameplayStatics, SpawnObject))
		{
			bFolded = Folder.FoldConstruct(Call, CreateObject);
		}
		else if (Owner->IsChildOf<UWidgetBlueprintLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UWidgetBlueprintLibrary, Create))
		{
			bFolded = Folder.FoldConstruct(Call, CreateWidget);
		}
		else if (Owner->IsChildOf<AActor>() && Name == GET_FUNCTION_NAME_CHECKED(AActor, AddComponent))
		{
			bFolded = Folder.FoldAddComponent(Call);
		}
		else if (Owner->IsChildOf<AActor>() && Name == GET_FUNCTION_NAME_CHECKED(AActor, AddComponentByClass))
		{
			bFolded = Folder.FoldConstruct(Call, AddComponent);
		}
		else if (Owner->IsChildOf<UKismetTextLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UKismetTextLibrary, Format))
		{
			bFolded = Folder.FoldFormatText(Call);
		}
		else if (Owner->IsChildOf<UKismetMathLibrary>() && (Name == GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, EqualEqual_ByteByte)
			|| Name == GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, NotEqual_ByteByte)))
		{
			bFolded = Folder.FoldEnumCompare(Call, Name == GET_FUNCTION_NAME_CHECKED(UKismetMathLibrary, EqualEqual_ByteByte));
		}
		else if (Owner->IsChildOf<UKismetNodeHelperLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UKismetNodeHelperLibrary, GetEnumeratorName))
		{
			bFolded = Folder.FoldEnumName(Call, UK2Node_GetEnumeratorName::StaticClass());
		}
		else if (Owner->IsChildOf<UKismetNodeHelperLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UKismetNodeHelperLibrary, GetEnumeratorUserFriendlyName))
		{
			bFolded = Folder.FoldEnumName(Call, UK2Node_GetEnumeratorNameAsString::StaticClass());
		}
		else if (Owner->IsChildOf<USubsystemBlueprintLibrary>())
		{
			if (Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetEngineSubsystem))
			{
				bFolded = Folder.FoldSubsystem(Call, TEXT("/Script/BlueprintGraph.K2Node_GetEngineSubsystem"), NAME_None);
			}
			else if (Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetLocalPlayerSubSystemFromPlayerController))
			{
				bFolded = Folder.FoldSubsystem(Call, TEXT("/Script/BlueprintGraph.K2Node_GetSubsystemFromPC"), TEXT("PlayerController"));
			}
			else if (Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetGameInstanceSubsystem)
				|| Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetWorldSubsystem)
				|| Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetLocalPlayerSubsystem)
#if MEATLOAD_UE5
				|| Name == GET_FUNCTION_NAME_CHECKED(USubsystemBlueprintLibrary, GetAudioEngineSubsystem)
#endif
				)
			{
				bFolded = Folder.FoldSubsystem(Call, TEXT("/Script/BlueprintGraph.K2Node_GetSubsystem"), TEXT("ContextObject"));
			}
		}
		else if (Owner->IsChildOf<UEditorSubsystemBlueprintLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UEditorSubsystemBlueprintLibrary, GetEditorSubsystem))
		{
			bFolded = Folder.FoldSubsystem(Call, TEXT("/Script/BlueprintGraph.K2Node_GetEditorSubsystem"), NAME_None);
		}
		else if (Owner->IsChildOf<UKismetNodeHelperLibrary>() && Name == GET_FUNCTION_NAME_CHECKED(UKismetNodeHelperLibrary, GetValidValue))
		{
			bFolded = Folder.FoldByteToEnum(Call);
		}
		Folds += bFolded ? 1 : 0;
	}
	for (bool bChanged = true; bChanged;)
	{
		bChanged = false;
		for (UEdGraphNode* Node : TArray<UEdGraphNode*>(Nodes))
		{
			UK2Node_CommutativeAssociativeBinaryOperator* Operator = Cast<UK2Node_CommutativeAssociativeBinaryOperator>(Node);
			if (Operator && !Folder.Removed.Contains(Node) && Folder.FoldOperatorChain(Operator))
			{
				bChanged = true;
				++Folds;
			}
		}
	}
	return Folds;
}
}
