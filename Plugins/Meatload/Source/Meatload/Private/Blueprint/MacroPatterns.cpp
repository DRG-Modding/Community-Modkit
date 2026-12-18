// Finds expanded macro bodies in rebuilt graphs and folds them back into macro instance nodes

#include "Blueprint/MacroPatterns.h"
#include "MeatloadCompat.h"

#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_DynamicCast.h"
#include "K2Node_Event.h"
#include "K2Node_ExecutionSequence.h"
#include "K2Node_MacroInstance.h"
#include "K2Node_MakeContainer.h"
#include "K2Node_StructOperation.h"
#include "K2Node_TemporaryVariable.h"
#include "K2Node_VariableGet.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Blueprint/StructureCopy.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Blueprint/ScriptGraphBuilder.h"
#include "UObject/Package.h"

DEFINE_LOG_CATEGORY_STATIC(LogMeatloadMacros, Log, All);

namespace UE::Meatload
{
namespace
{
	const TCHAR* MacroLibraries[] = {
		TEXT("/Engine/EditorBlueprintResources/StandardMacros.StandardMacros"),
		TEXT("/Engine/EditorBlueprintResources/ActorMacros.ActorMacros"),
		TEXT("/Engine/EditorBlueprintResources/ActorComponentMacros.ActorComponentMacros"),
	};

	const TCHAR* EnterPrefix = TEXT("ProbeEnter_");
	const TCHAR* InPrefix = TEXT("ProbeIn_");
	const TCHAR* ExecPrefix = TEXT("ProbeExec_");
	const TCHAR* OutPrefix = TEXT("ProbeOut_");

	struct FPinRef
	{
		int32 Node = INDEX_NONE;
		FName Pin;

		bool operator==(const FPinRef& Other) const { return Node == Other.Node && Pin == Other.Pin; }
		friend uint32 GetTypeHash(const FPinRef& Ref) { return HashCombine(static_cast<uint32>(Ref.Node), GetTypeHash(Ref.Pin)); }
	};

	struct FPatternLink
	{
		int32 From = INDEX_NONE;
		FName FromPin;
		int32 To = INDEX_NONE;
		FName ToPin;
	};

	struct FPatternNode
	{
		FString Signature;
		// Unlinked data inputs and their literal
		TMap<FName, FString> Defaults;
		// Pure nodes that only feed macro outputs exist only where that output was used
		bool bOptional = false;
	};

	struct FMacroPattern
	{
		TSoftObjectPtr<UEdGraph> MacroGraph;
		FString Name;
		TArray<FPatternNode> Nodes;
		TArray<FPatternLink> Links;
		TMap<FName, TArray<FPinRef>> ExecIn;
		TMap<FName, TArray<FPinRef>> DataIn;
		TMap<FName, TArray<FPinRef>> ExecOut;
		TMap<FName, FPinRef> DataOut;
	};

	bool IsExecPin(const UEdGraphPin* Pin)
	{
		return Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
	}

	bool SameLiteral(const FString& A, const FString& B)
	{
		if (A == B)
		{
			return true;
		}
		return A.IsNumeric() && B.IsNumeric() && FMath::IsNearlyEqual(FCString::Atod(*A), FCString::Atod(*B), 1e-6);
	}

	bool ParseIndexedName(const FString& Name, const TCHAR* Prefix, int32& OutIndex)
	{
		if (!Name.StartsWith(Prefix))
		{
			return false;
		}
		return LexTryParseString(OutIndex, *Name.RightChop(FCString::Strlen(Prefix)));
	}

	// ---- Probe blueprint: one macro instance with every pin wired to a recognisable boundary node

	FEdGraphPinType MakeProbeType(FEdGraphPinType Type)
	{
		Type.bIsReference = false;
		Type.bIsConst = false;
		if (Type.PinCategory == UEdGraphSchema_K2::PC_Wildcard)
		{
			Type.PinCategory = UEdGraphSchema_K2::PC_Int;
			Type.PinSubCategory = NAME_None;
			Type.PinSubCategoryObject = nullptr;
		}
		if (Type.PinValueType.TerminalCategory == UEdGraphSchema_K2::PC_Wildcard)
		{
			Type.PinValueType.TerminalCategory = UEdGraphSchema_K2::PC_Int;
		}
		return Type;
	}

	template<typename NodeType>
	NodeType* SpawnNode(UEdGraph* Graph, TFunctionRef<void(NodeType*)> Init)
	{
		FGraphNodeCreator<NodeType> Creator(*Graph);
		NodeType* Node = Creator.CreateNode(false);
		Init(Node);
		Creator.Finalize();
		return Node;
	}

	UK2Node_VariableSet* SpawnSet(UEdGraph* Graph, FName VarName)
	{
		return SpawnNode<UK2Node_VariableSet>(Graph, [VarName](UK2Node_VariableSet* N) { N->VariableReference.SetSelfMember(VarName); });
	}

	// EntryMask picks which exec inputs are wired: code reachable only from an unwired input is pruned by the compiler
	UBlueprint* CompileProbe(UBlueprint* Library, UEdGraph* MacroGraph, uint32 EntryMask, TArray<FName>& OutExecIn, TArray<FName>& OutDataIn, TArray<FName>& OutExecOut, TArray<FName>& OutDataOut, FString& OutError)
	{
		UClass* ParentClass = Library->ParentClass;
		if (!ParentClass || ParentClass == UObject::StaticClass())
		{
			ParentClass = AActor::StaticClass();
		}

		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/BlueprintReconstruction/Probe_%s_%s_%u"), *Library->GetName(), *MacroGraph->GetName(), EntryMask));
		Package->SetFlags(RF_Transient);
		const FName ProbeName = MakeUniqueObjectName(Package, UBlueprint::StaticClass(), FName(*(TEXT("MacroProbe_") + MacroGraph->GetName())));
		UBlueprint* Probe = FKismetEditorUtilities::CreateBlueprint(ParentClass, Package, ProbeName, BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
		UEdGraph* Graph = Probe ? FBlueprintEditorUtils::FindEventGraph(Probe) : nullptr;
		if (!Graph)
		{
			OutError = TEXT("could not create a probe blueprint");
			return nullptr;
		}
		const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();

		UK2Node_MacroInstance* Macro = SpawnNode<UK2Node_MacroInstance>(Graph, [MacroGraph](UK2Node_MacroInstance* N) { N->SetMacroGraph(MacroGraph); });
		for (const UEdGraphPin* Pin : Macro->Pins)
		{
			if (Pin->bHidden)
			{
				continue;
			}
			TArray<FName>& List = Pin->Direction == EGPD_Input ? (IsExecPin(Pin) ? OutExecIn : OutDataIn) : (IsExecPin(Pin) ? OutExecOut : OutDataOut);
			List.Add(Pin->PinName);
		}
		if (OutExecIn.Num() == 0)
		{
			OutError = TEXT("pure macro");
			return nullptr;
		}

		// Nodes are reconstructed as variables are added, so pins are always looked up again by name
		auto MacroPin = [&Macro](FName Name, EEdGraphPinDirection Direction) { return Macro->FindPin(Name, Direction); };

		for (int32 Index = 0; Index < OutDataIn.Num(); ++Index)
		{
			FBlueprintEditorUtils::AddMemberVariable(Probe, FName(*FString::Printf(TEXT("%s%d"), InPrefix, Index)), MakeProbeType(MacroPin(OutDataIn[Index], EGPD_Input)->PinType));
		}
		FKismetEditorUtilities::CompileBlueprint(Probe, EBlueprintCompileOptions::RegenerateSkeletonOnly | EBlueprintCompileOptions::SkipGarbageCollection);
		for (int32 Index = 0; Index < OutDataIn.Num(); ++Index)
		{
			const FName VarName(*FString::Printf(TEXT("%s%d"), InPrefix, Index));
			UK2Node_VariableGet* Get = SpawnNode<UK2Node_VariableGet>(Graph, [VarName](UK2Node_VariableGet* N) { N->VariableReference.SetSelfMember(VarName); });
			Schema->TryCreateConnection(Get->FindPin(VarName, EGPD_Output), MacroPin(OutDataIn[Index], EGPD_Input));
		}

		for (int32 Index = 0; Index < OutExecOut.Num(); ++Index)
		{
			FEdGraphPinType BoolType;
			BoolType.PinCategory = UEdGraphSchema_K2::PC_Boolean;
			FBlueprintEditorUtils::AddMemberVariable(Probe, FName(*FString::Printf(TEXT("%s%d"), ExecPrefix, Index)), BoolType);
		}
		for (int32 Index = 0; Index < OutDataOut.Num(); ++Index)
		{
			FBlueprintEditorUtils::AddMemberVariable(Probe, FName(*FString::Printf(TEXT("%s%d"), OutPrefix, Index)), MakeProbeType(MacroPin(OutDataOut[Index], EGPD_Output)->PinType));
		}
		FKismetEditorUtilities::CompileBlueprint(Probe, EBlueprintCompileOptions::RegenerateSkeletonOnly | EBlueprintCompileOptions::SkipGarbageCollection);

		for (int32 Index = 0; Index < OutExecIn.Num(); ++Index)
		{
			if (!(EntryMask & (1u << Index)))
			{
				continue;
			}
			const FName EventName(*FString::Printf(TEXT("%s%d"), EnterPrefix, Index));
			UK2Node_CustomEvent* Event = SpawnNode<UK2Node_CustomEvent>(Graph, [EventName](UK2Node_CustomEvent* N) { N->CustomFunctionName = EventName; });
			Event->FindPin(UEdGraphSchema_K2::PN_Then)->MakeLinkTo(MacroPin(OutExecIn[Index], EGPD_Input));
		}

		// Each exec output sets its own marker; data outputs are read after the first one
		UEdGraphPin* ChainEnd = nullptr;
		for (int32 Index = 0; Index < OutExecOut.Num(); ++Index)
		{
			const FName VarName(*FString::Printf(TEXT("%s%d"), ExecPrefix, Index));
			UK2Node_VariableSet* Marker = SpawnSet(Graph, VarName);
			Schema->TrySetDefaultValue(*Marker->FindPin(VarName, EGPD_Input), TEXT("true"), false);
			MacroPin(OutExecOut[Index], EGPD_Output)->MakeLinkTo(Marker->GetExecPin());
			if (Index == 0)
			{
				ChainEnd = UE::MeatloadCompat::GetThenPin(Marker);
			}
		}
		for (int32 Index = 0; Index < OutDataOut.Num() && ChainEnd; ++Index)
		{
			const FName VarName(*FString::Printf(TEXT("%s%d"), OutPrefix, Index));
			UK2Node_VariableSet* Sink = SpawnSet(Graph, VarName);
			Schema->TryCreateConnection(MacroPin(OutDataOut[Index], EGPD_Output), Sink->FindPin(VarName, EGPD_Input));
			ChainEnd->MakeLinkTo(Sink->GetExecPin());
			ChainEnd = UE::MeatloadCompat::GetThenPin(Sink);
		}

		FCompilerResultsLog Log;
		#if MEATLOAD_UE5
		Log.SetSilentMode(true);
#else
		Log.bSilentMode = true;
#endif
		FKismetEditorUtilities::CompileBlueprint(Probe, EBlueprintCompileOptions::SkipGarbageCollection | EBlueprintCompileOptions::SkipSave, &Log);
		if (Log.NumErrors > 0 || !Probe->GeneratedClass)
		{
			OutError = FString::Printf(TEXT("probe failed to compile (%d errors)"), Log.NumErrors);
			for (const TSharedRef<FTokenizedMessage>& Message : Log.Messages)
			{
				if (Message->GetSeverity() == EMessageSeverity::Error)
				{
					OutError += TEXT(": ") + Message->ToText().ToString();
					break;
				}
			}
			return nullptr;
		}
		return Probe;
	}

	// Rebuilds the compiled probe with the plain builder and reads the macro body off the result
	bool ExtractPattern(UBlueprint* Probe, const TArray<FName>& ExecInNames, const TArray<FName>& DataInNames, const TArray<FName>& ExecOutNames, const TArray<FName>& DataOutNames, FMacroPattern& Out, FString& OutError)
	{
		UBlueprintGeneratedClass* ProbeClass = Cast<UBlueprintGeneratedClass>(Probe->GeneratedClass);
		UBlueprint* Copy = FKismetEditorUtilities::CreateBlueprint(Probe->ParentClass, Probe->GetPackage(), MakeUniqueObjectName(Probe->GetPackage(), UBlueprint::StaticClass(), FName(*(Probe->GetName() + TEXT("_Rebuilt")))),
			BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass());
		if (!ProbeClass || !Copy)
		{
			OutError = TEXT("could not create the probe copy");
			return false;
		}
		UE::Meatload::FReconstructOptions ReconstructOptions;
		ReconstructOptions.bRebuildGraphs = false;
		UE::Meatload::ReconstructStructure(ProbeClass, Copy, ReconstructOptions);

		FRebuildOptions RebuildOptions;
		RebuildOptions.bResolveMacros = false;
		RebuildOptions.bLayout = false;
		const FRebuildResult Rebuild = RebuildGraphs(ProbeClass, Copy, RebuildOptions);
		if (Rebuild.Warnings.Num() > 0)
		{
			OutError = TEXT("rebuild warning: ") + Rebuild.Warnings[0];
			return false;
		}

		TMap<const UEdGraphNode*, int32> EnterNodes;
		TMap<const UEdGraphNode*, int32> InNodes;
		TMap<const UEdGraphNode*, int32> ExecSinks;
		TMap<const UEdGraphNode*, int32> DataSinks;
		TMap<const UEdGraphNode*, int32> PatternIndex;
		TArray<UEdGraphNode*> PatternNodes;

		for (UEdGraph* Page : Copy->UbergraphPages)
		{
			for (UEdGraphNode* Node : Page->Nodes)
			{
				int32 Index = INDEX_NONE;
				if (const UK2Node_Event* Event = Cast<UK2Node_Event>(Node))
				{
					if (ParseIndexedName(Event->GetFunctionName().ToString(), EnterPrefix, Index))
					{
						EnterNodes.Add(Node, Index);
					}
					continue;
				}
				if (const UK2Node_VariableGet* Get = Cast<UK2Node_VariableGet>(Node))
				{
					if (ParseIndexedName(Get->GetVarName().ToString(), InPrefix, Index))
					{
						InNodes.Add(Node, Index);
						continue;
					}
				}
				if (const UK2Node_VariableSet* Set = Cast<UK2Node_VariableSet>(Node))
				{
					const FString VarName = Set->GetVarName().ToString();
					if (ParseIndexedName(VarName, ExecPrefix, Index))
					{
						ExecSinks.Add(Node, Index);
						continue;
					}
					if (ParseIndexedName(VarName, OutPrefix, Index))
					{
						DataSinks.Add(Node, Index);
						continue;
					}
				}
				PatternIndex.Add(Node, PatternNodes.Num());
				PatternNodes.Add(Node);
				Out.Nodes.AddDefaulted_GetRef().Signature = GetNodeSignature(Node);
			}
		}
		if (PatternNodes.Num() == 0)
		{
			OutError = TEXT("empty body");
			return false;
		}

		for (int32 NodeIndex = 0; NodeIndex < PatternNodes.Num(); ++NodeIndex)
		{
			for (const UEdGraphPin* Pin : PatternNodes[NodeIndex]->Pins)
			{
				const FPinRef Ref{ NodeIndex, Pin->PinName };
				if (Pin->Direction == EGPD_Input)
				{
					if (Pin->LinkedTo.Num() == 0)
					{
						if (!IsExecPin(Pin) && !Pin->bHidden)
						{
							Out.Nodes[NodeIndex].Defaults.Add(Pin->PinName, Pin->GetDefaultAsString());
						}
						continue;
					}
					for (const UEdGraphPin* Linked : Pin->LinkedTo)
					{
						const UEdGraphNode* Source = Linked->GetOwningNode();
						if (PatternIndex.Contains(Source))
						{
							continue;
						}
						if (const int32* Enter = EnterNodes.Find(Source))
						{
							Out.ExecIn.FindOrAdd(ExecInNames[*Enter]).AddUnique(Ref);
						}
						else if (const int32* In = InNodes.Find(Source))
						{
							Out.DataIn.FindOrAdd(DataInNames[*In]).AddUnique(Ref);
						}
						else
						{
							OutError = FString::Printf(TEXT("unexpected input %s.%s"), *Source->GetName(), *Linked->PinName.ToString());
							return false;
						}
					}
				}
				else
				{
					for (const UEdGraphPin* Linked : Pin->LinkedTo)
					{
						const UEdGraphNode* Target = Linked->GetOwningNode();
						if (const int32* TargetIndex = PatternIndex.Find(Target))
						{
							Out.Links.Add({ NodeIndex, Pin->PinName, *TargetIndex, Linked->PinName });
						}
						else if (const int32* Exec = ExecSinks.Find(Target))
						{
							Out.ExecOut.FindOrAdd(ExecOutNames[*Exec]).AddUnique(Ref);
						}
						else if (const int32* Data = DataSinks.Find(Target))
						{
							if (!IsExecPin(Linked))
							{
								Out.DataOut.Add(DataOutNames[*Data], Ref);
							}
						}
						else
						{
							OutError = FString::Printf(TEXT("unexpected output to %s.%s"), *Target->GetName(), *Linked->PinName.ToString());
							return false;
						}
					}
				}
			}
		}

		// Optional: pure nodes whose outputs reach nothing but macro outputs or other optional nodes
		for (bool bChanged = true; bChanged;)
		{
			bChanged = false;
			for (int32 NodeIndex = 0; NodeIndex < PatternNodes.Num(); ++NodeIndex)
			{
				FPatternNode& PatternNode = Out.Nodes[NodeIndex];
				if (PatternNode.bOptional || PatternNodes[NodeIndex]->Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return IsExecPin(Pin); }))
				{
					continue;
				}
				bool bFeedsOnlyOutputs = true;
				for (const FPatternLink& Link : Out.Links)
				{
					if (Link.From == NodeIndex && !Out.Nodes[Link.To].bOptional)
					{
						bFeedsOnlyOutputs = false;
						break;
					}
				}
				if (bFeedsOnlyOutputs)
				{
					PatternNode.bOptional = true;
					bChanged = true;
				}
			}
		}
		return true;
	}

	TArray<FMacroPattern>& GetPatterns()
	{
		static TArray<FMacroPattern> Patterns;
		static bool bBuilt = false;
		if (bBuilt)
		{
			return Patterns;
		}
		bBuilt = true;

		for (const TCHAR* LibraryPath : MacroLibraries)
		{
			UBlueprint* Library = LoadObject<UBlueprint>(nullptr, LibraryPath);
			if (!Library)
			{
				continue;
			}
			for (UEdGraph* MacroGraph : Library->MacroGraphs)
			{
				const FString MacroName = Library->GetName() + TEXT(":") + MacroGraph->GetName();
				constexpr int32 MaxVariantEntries = 6;
				uint32 AllEntries = ~0u;
				int32 NumEntries = 0;
				for (uint32 Mask = AllEntries; ; )
				{
					TArray<FName> ExecIn, DataIn, ExecOut, DataOut;
					FString Error;
					FMacroPattern Pattern;
					Pattern.MacroGraph = MacroGraph;
					UBlueprint* Probe = CompileProbe(Library, MacroGraph, Mask, ExecIn, DataIn, ExecOut, DataOut, Error);
					if (Mask == ~0u)
					{
						NumEntries = ExecIn.Num();
						AllEntries = NumEntries >= 32 ? ~0u : (1u << NumEntries) - 1;
					}
					Pattern.Name = FString::Printf(TEXT("%s[%x]"), *MacroName, Mask == ~0u ? AllEntries : Mask);
					if (!Probe || !ExtractPattern(Probe, ExecIn, DataIn, ExecOut, DataOut, Pattern, Error))
					{
						UE_LOG(LogMeatloadMacros, Log, TEXT("No pattern for %s: %s"), *Pattern.Name, *Error);
					}
					else
					{
						UE_LOG(LogMeatloadMacros, Log, TEXT("Pattern %s: %d nodes, %d links"), *Pattern.Name, Pattern.Nodes.Num(), Pattern.Links.Num());
						Patterns.Add(MoveTemp(Pattern));
					}

					// Then smaller sets of wired exec inputs, for macros with several
					if (NumEntries <= 1 || NumEntries > MaxVariantEntries)
					{
						break;
					}
					// Only sets that keep the first input, which drives the body; the others alone are too small to trust
					Mask = (Mask == ~0u ? AllEntries : Mask) - 2;
					if (!(Mask & 1u) || Mask > AllEntries)
					{
						break;
					}
				}
			}
		}

		// Larger bodies first, so a macro is never claimed by a smaller one it contains
		Patterns.StableSort([](const FMacroPattern& A, const FMacroPattern& B) { return A.Nodes.Num() > B.Nodes.Num(); });
		UE_LOG(LogMeatloadMacros, Display, TEXT("Built %d macro pattern(s)"), Patterns.Num());
		return Patterns;
	}

	// ---- Matching

	bool SameSource(const UEdGraphPin* A, const UEdGraphPin* B)
	{
		if (A == B)
		{
			return true;
		}
		const UK2Node_VariableGet* GetA = Cast<UK2Node_VariableGet>(A->GetOwningNode());
		const UK2Node_VariableGet* GetB = Cast<UK2Node_VariableGet>(B->GetOwningNode());
		if (!GetA || !GetB || A->PinName != B->PinName)
		{
			return false;
		}
		const FMemberReference& RefA = GetA->VariableReference;
		const FMemberReference& RefB = GetB->VariableReference;
		const UEdGraphPin* SelfA = GetA->FindPin(UEdGraphSchema_K2::PN_Self);
		const UEdGraphPin* SelfB = GetB->FindPin(UEdGraphSchema_K2::PN_Self);
		return RefA.GetMemberName() == RefB.GetMemberName() && RefA.IsSelfContext() == RefB.IsSelfContext()
			&& RefA.IsLocalScope() == RefB.IsLocalScope() && RefA.GetMemberScopeName() == RefB.GetMemberScopeName()
			&& RefA.GetMemberParentClass() == RefB.GetMemberParentClass()
			&& (!SelfA || SelfA->LinkedTo.Num() == 0) && (!SelfB || SelfB->LinkedTo.Num() == 0);
	}

	struct FMatch
	{
		TArray<UEdGraphNode*> Mapped;
		TMap<FName, UEdGraphPin*> InSources;
		TMap<FName, FString> InLiterals;
		TArray<TPair<UEdGraphPin*, FName>> ExecInLinks;
		TArray<TPair<FName, UEdGraphPin*>> OutLinks;
	};

	class FMatcher
	{
	public:
		FMatcher(const FMacroPattern& InPattern, const TSet<UEdGraphNode*>& InCandidates)
			: Pattern(InPattern)
			, Candidates(InCandidates)
		{
			Map.SetNumZeroed(Pattern.Nodes.Num());
			Absent.SetNumZeroed(Pattern.Nodes.Num());
			for (const TPair<FName, TArray<FPinRef>>& Pair : Pattern.DataIn)
			{
				for (const FPinRef& Ref : Pair.Value)
				{
					DataInRole.Add(Ref, Pair.Key);
				}
			}
			for (const TPair<FName, TArray<FPinRef>>& Pair : Pattern.ExecIn)
			{
				for (const FPinRef& Ref : Pair.Value)
				{
					ExecInRole.Add(Ref, Pair.Key);
				}
			}
			for (const TPair<FName, TArray<FPinRef>>& Pair : Pattern.ExecOut)
			{
				for (const FPinRef& Ref : Pair.Value)
				{
					OutRole.Add(Ref, Pair.Key);
				}
			}
			for (const TPair<FName, FPinRef>& Pair : Pattern.DataOut)
			{
				OutRole.Add(Pair.Value, Pair.Key);
			}
		}

		bool TryAt(int32 Anchor, UEdGraphNode* Node, FMatch& OutMatch)
		{
			Map[Anchor] = Node;
			Used.Add(Node);
			const bool bMatched = Extend(0);
			if (bMatched)
			{
				OutMatch = Result;
			}
			return bMatched;
		}

	private:
		bool Extend(int32 Depth)
		{
			if (Depth > 256)
			{
				return false;
			}
			for (const FPatternLink& Link : Pattern.Links)
			{
				const bool bFromOpen = !Map[Link.From] && !Absent[Link.From];
				const bool bToOpen = !Map[Link.To] && !Absent[Link.To];
				if (Map[Link.From] && bToOpen)
				{
					return ExtendAcross(Link.To, Map[Link.From]->FindPin(Link.FromPin, EGPD_Output), Link.ToPin, Depth);
				}
				if (Map[Link.To] && bFromOpen)
				{
					return ExtendAcross(Link.From, Map[Link.To]->FindPin(Link.ToPin, EGPD_Input), Link.FromPin, Depth);
				}
			}
			for (int32 NodeIndex = 0; NodeIndex < Pattern.Nodes.Num(); ++NodeIndex)
			{
				if (!Map[NodeIndex] && !Absent[NodeIndex] && !Pattern.Nodes[NodeIndex].bOptional)
				{
					return false;
				}
			}
			return Verify();
		}

		bool ExtendAcross(int32 Target, const UEdGraphPin* FromPin, FName TargetPin, int32 Depth)
		{
			if (FromPin)
			{
				for (const UEdGraphPin* Linked : FromPin->LinkedTo)
				{
					UEdGraphNode* Candidate = Linked->GetOwningNode();
					if (Linked->PinName != TargetPin || Used.Contains(Candidate) || !Candidates.Contains(Candidate)
						|| GetNodeSignature(Candidate) != Pattern.Nodes[Target].Signature)
					{
						continue;
					}
					Map[Target] = Candidate;
					Used.Add(Candidate);
					if (Extend(Depth + 1))
					{
						return true;
					}
					Used.Remove(Candidate);
					Map[Target] = nullptr;
				}
			}
			if (Pattern.Nodes[Target].bOptional)
			{
				Absent[Target] = true;
				if (Extend(Depth + 1))
				{
					return true;
				}
				Absent[Target] = false;
			}
			return false;
		}

		int32 IndexOf(const UEdGraphNode* Node) const
		{
			return Map.IndexOfByKey(Node);
		}

		bool IsPatternLink(int32 From, FName FromPin, int32 To, FName ToPin) const
		{
			return Pattern.Links.ContainsByPredicate([&](const FPatternLink& Link)
			{
				return Link.From == From && Link.FromPin == FromPin && Link.To == To && Link.ToPin == ToPin;
			});
		}

		bool Verify()
		{
			Result = FMatch();
			TMap<FName, TArray<const UEdGraphPin*>> SourcesByInput;

			for (const FPatternLink& Link : Pattern.Links)
			{
				if (!Map[Link.From] || !Map[Link.To])
				{
					if ((Map[Link.From] && !Pattern.Nodes[Link.To].bOptional) || (Map[Link.To] && !Pattern.Nodes[Link.From].bOptional))
					{
						return false;
					}
					continue;
				}
				const UEdGraphPin* FromPin = Map[Link.From]->FindPin(Link.FromPin, EGPD_Output);
				const UEdGraphPin* ToPin = Map[Link.To]->FindPin(Link.ToPin, EGPD_Input);
				if (!FromPin || !ToPin || !FromPin->LinkedTo.Contains(ToPin))
				{
					return false;
				}
			}

			for (int32 NodeIndex = 0; NodeIndex < Map.Num(); ++NodeIndex)
			{
				UEdGraphNode* Node = Map[NodeIndex];
				if (!Node)
				{
					continue;
				}
				for (UEdGraphPin* Pin : Node->Pins)
				{
					const FPinRef Ref{ NodeIndex, Pin->PinName };
					if (Pin->Direction == EGPD_Input)
					{
						const FName* DataRole = DataInRole.Find(Ref);
						const FName* ExecRole = ExecInRole.Find(Ref);
						if (Pin->LinkedTo.Num() == 0)
						{
							if (DataRole)
							{
								SourcesByInput.FindOrAdd(*DataRole).Add(Pin);
							}
							else if (const FString* Literal = Pattern.Nodes[NodeIndex].Defaults.Find(Pin->PinName))
							{
								if (!SameLiteral(*Literal, Pin->GetDefaultAsString()))
								{
									return false;
								}
							}
							continue;
						}
						for (UEdGraphPin* Linked : Pin->LinkedTo)
						{
							const int32 SourceIndex = IndexOf(Linked->GetOwningNode());
							if (SourceIndex != INDEX_NONE)
							{
								if (!IsPatternLink(SourceIndex, Linked->PinName, NodeIndex, Pin->PinName))
								{
									return false;
								}
							}
							else if (DataRole)
							{
								SourcesByInput.FindOrAdd(*DataRole).Add(Pin);
							}
							else if (ExecRole)
							{
								Result.ExecInLinks.Emplace(Linked, *ExecRole);
							}
							else
							{
								return false;
							}
						}
					}
					else
					{
						const FName* Role = OutRole.Find(Ref);
						for (UEdGraphPin* Linked : Pin->LinkedTo)
						{
							const int32 TargetIndex = IndexOf(Linked->GetOwningNode());
							if (TargetIndex != INDEX_NONE)
							{
								if (!IsPatternLink(NodeIndex, Pin->PinName, TargetIndex, Linked->PinName))
								{
									return false;
								}
							}
							else if (Role)
							{
								Result.OutLinks.Emplace(*Role, Linked);
							}
							else
							{
								return false;
							}
						}
					}
				}
			}

			// Every use of one macro input must read the same value
			for (const TPair<FName, TArray<const UEdGraphPin*>>& Pair : SourcesByInput)
			{
				const UEdGraphPin* First = Pair.Value[0];
				for (const UEdGraphPin* Pin : Pair.Value)
				{
					if (Pin->LinkedTo.Num() > 1 || Pin->LinkedTo.Num() != First->LinkedTo.Num())
					{
						return false;
					}
					if (Pin->LinkedTo.Num() == 0 ? !SameLiteral(Pin->GetDefaultAsString(), First->GetDefaultAsString()) : !SameSource(Pin->LinkedTo[0], First->LinkedTo[0]))
					{
						return false;
					}
				}
				if (First->LinkedTo.Num() == 1)
				{
					Result.InSources.Add(Pair.Key, First->LinkedTo[0]);
				}
				else
				{
					Result.InLiterals.Add(Pair.Key, First->GetDefaultAsString());
				}
			}

			for (UEdGraphNode* Node : Map)
			{
				if (Node)
				{
					Result.Mapped.Add(Node);
				}
			}
			return true;
		}

		const FMacroPattern& Pattern;
		const TSet<UEdGraphNode*>& Candidates;
		TArray<UEdGraphNode*> Map;
		TArray<bool> Absent;
		TSet<UEdGraphNode*> Used;
		TMap<FPinRef, FName> DataInRole;
		TMap<FPinRef, FName> ExecInRole;
		TMap<FPinRef, FName> OutRole;
		FMatch Result;
	};

	UK2Node_MacroInstance* Substitute(UEdGraph* Graph, UEdGraph* MacroGraph, const FMatch& Match, TArray<UEdGraphNode*>& OutRemoved)
	{
		const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
		UK2Node_MacroInstance* Macro = SpawnNode<UK2Node_MacroInstance>(Graph, [MacroGraph, &Match](UK2Node_MacroInstance* N)
		{
			N->SetMacroGraph(MacroGraph);
			N->NodePosX = Match.Mapped[0]->NodePosX;
			N->NodePosY = Match.Mapped[0]->NodePosY;
		});

		// Sources first, so wildcard pins take their types before outputs are wired
		TSet<UEdGraphNode*> SourceNodes;
		for (const TPair<FName, UEdGraphPin*>& Source : Match.InSources)
		{
			SourceNodes.Add(Source.Value->GetOwningNode());
			Schema->TryCreateConnection(Source.Value, Macro->FindPin(Source.Key, EGPD_Input));
		}
		for (const TPair<FName, FString>& Literal : Match.InLiterals)
		{
			if (UEdGraphPin* Pin = Macro->FindPin(Literal.Key, EGPD_Input))
			{
				Schema->TrySetDefaultValue(*Pin, Literal.Value, false);
			}
		}

		for (UEdGraphNode* Node : Match.Mapped)
		{
			for (UEdGraphPin* Pin : Node->Pins)
			{
				for (UEdGraphPin* Linked : Pin->LinkedTo)
				{
					SourceNodes.Add(Linked->GetOwningNode());
				}
			}
		}

		for (const TPair<UEdGraphPin*, FName>& ExecIn : Match.ExecInLinks)
		{
			if (UEdGraphPin* Pin = Macro->FindPin(ExecIn.Value, EGPD_Input))
			{
				ExecIn.Key->MakeLinkTo(Pin);
			}
		}
		for (UEdGraphNode* Node : Match.Mapped)
		{
			Node->BreakAllNodeLinks();
		}
		for (const TPair<FName, UEdGraphPin*>& Out : Match.OutLinks)
		{
			if (UEdGraphPin* Pin = Macro->FindPin(Out.Key, EGPD_Output))
			{
				if (IsExecPin(Pin))
				{
					Pin->MakeLinkTo(Out.Value);
				}
				else
				{
					Schema->TryCreateConnection(Pin, Out.Value);
				}
			}
		}
		for (UEdGraphNode* Node : Match.Mapped)
		{
			Graph->RemoveNode(Node);
			OutRemoved.Add(Node);
		}

		// Variable reads that only fed the macro body are left dangling; one read now feeds the macro pin
		for (UEdGraphNode* Node : SourceNodes)
		{
			if (Match.Mapped.Contains(Node) || !Node->IsA<UK2Node_VariableGet>())
			{
				continue;
			}
			const bool bUnused = !Node->Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return Pin->Direction == EGPD_Output && Pin->LinkedTo.Num() > 0; });
			if (bUnused)
			{
				Node->BreakAllNodeLinks();
				Graph->RemoveNode(Node);
				OutRemoved.Add(Node);
			}
		}
		return Macro;
	}
}

FString GetNodeSignature(const UEdGraphNode* Node)
{
	if (const UK2Node_CallFunction* Call = Cast<UK2Node_CallFunction>(Node))
	{
		const UFunction* Function = Call->GetTargetFunction();
		return TEXT("Call|") + (Function ? Function->GetPathName() : Call->FunctionReference.GetMemberName().ToString());
	}
	const FString Class = Node->GetClass()->GetName();
	if (const UK2Node_Variable* Variable = Cast<UK2Node_Variable>(Node))
	{
		return Class + TEXT("|") + Variable->GetVarName().ToString();
	}
	if (const UK2Node_TemporaryVariable* Temp = Cast<UK2Node_TemporaryVariable>(Node))
	{
		return Class + TEXT("|") + Temp->VariableType.PinCategory.ToString() + TEXT("|") + FString::FromInt((int32)Temp->VariableType.ContainerType);
	}
	if (const UK2Node_DynamicCast* CastNode = Cast<UK2Node_DynamicCast>(Node))
	{
		return Class + TEXT("|") + GetPathNameSafe(CastNode->TargetType);
	}
	if (const UK2Node_StructOperation* StructNode = Cast<UK2Node_StructOperation>(Node))
	{
		return Class + TEXT("|") + GetPathNameSafe(StructNode->StructType);
	}
	if (const UK2Node_MacroInstance* MacroNode = Cast<UK2Node_MacroInstance>(Node))
	{
		return Class + TEXT("|") + GetPathNameSafe(MacroNode->GetMacroGraph());
	}
	if (Node->IsA<UK2Node_ExecutionSequence>() || Node->IsA<UK2Node_MakeContainer>())
	{
		int32 Count = 0;
		for (const UEdGraphPin* Pin : Node->Pins)
		{
			Count += (Node->IsA<UK2Node_ExecutionSequence>() ? Pin->Direction == EGPD_Output : Pin->Direction == EGPD_Input) ? 1 : 0;
		}
		return Class + TEXT("|") + FString::FromInt(Count);
	}
	return Class;
}

int32 GetMacroPatternCount()
{
	return GetPatterns().Num();
}

int32 ResolveMacros(UEdGraph* Graph, TArray<UEdGraphNode*>& Nodes, TArray<FString>& OutWarnings)
{
	const TArray<FMacroPattern>& Patterns = GetPatterns();
	int32 Count = 0;
	for (const FMacroPattern& Pattern : Patterns)
	{
		UEdGraph* MacroGraph = Pattern.MacroGraph.Get();
		if (!MacroGraph)
		{
			continue;
		}
		for (bool bFound = true; bFound;)
		{
			bFound = false;
			TSet<UEdGraphNode*> Candidates(Nodes);
			TMap<FString, TArray<UEdGraphNode*>> BySignature;
			for (UEdGraphNode* Node : Nodes)
			{
				BySignature.FindOrAdd(GetNodeSignature(Node)).Add(Node);
			}

			// Anchor on the required node kind that is rarest in this graph
			int32 Anchor = INDEX_NONE;
			int32 AnchorCount = MAX_int32;
			for (int32 NodeIndex = 0; NodeIndex < Pattern.Nodes.Num(); ++NodeIndex)
			{
				if (Pattern.Nodes[NodeIndex].bOptional)
				{
					continue;
				}
				const TArray<UEdGraphNode*>* Found = BySignature.Find(Pattern.Nodes[NodeIndex].Signature);
				const int32 NumFound = Found ? Found->Num() : 0;
				if (NumFound < AnchorCount)
				{
					Anchor = NodeIndex;
					AnchorCount = NumFound;
				}
			}
			if (Anchor == INDEX_NONE || AnchorCount == 0)
			{
				break;
			}

			for (UEdGraphNode* Candidate : BySignature[Pattern.Nodes[Anchor].Signature])
			{
				FMatcher Matcher(Pattern, Candidates);
				FMatch Match;
				if (!Matcher.TryAt(Anchor, Candidate, Match))
				{
					continue;
				}
				TArray<UEdGraphNode*> Removed;
				UK2Node_MacroInstance* Macro = Substitute(Graph, MacroGraph, Match, Removed);
				Nodes.RemoveAll([&Removed](const UEdGraphNode* Node) { return Removed.Contains(Node); });
				Nodes.Add(Macro);
				++Count;
				bFound = true;
				break;
			}
		}
	}
	return Count;
}
}
