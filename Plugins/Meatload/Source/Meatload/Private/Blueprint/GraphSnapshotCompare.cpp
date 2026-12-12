// Compares two blueprint graph snapshots and scores how much of the expected graph the actual one reproduces

#include "Blueprint/BlueprintReconstruction.h"

#include "Hash/CityHash.h"

namespace UE::Meatload
{
namespace
{
	constexpr int32 RefinementRounds = 3;
	constexpr int32 MaxListedNodes = 50;

	struct FSnapPin
	{
		FString Name;
		FString Dir;
		FString Type;
		FString Default;
		FString Value;
		bool bHasDefault = false;
		TArray<FString> Links;
	};

	struct FSnapNode
	{
		FString Id;
		FString Class;
		FString Identity;
		FString Title;
		TArray<FSnapPin> Pins;
	};

	struct FSnapGraph
	{
		FString Name;
		FString Kind;
		TArray<FSnapNode> Nodes;
		TMap<FString, int32> IdToIndex;
	};

	struct FCounts
	{
		int32 ExpectedNodes = 0;
		int32 ActualNodes = 0;
		int32 MatchedNodes = 0;
		int32 ExpectedLinks = 0;
		int32 ActualLinks = 0;
		int32 MatchedLinks = 0;
		int32 CheckedDefaults = 0;
		int32 MatchedDefaults = 0;
		int32 ExpectedMacros = 0;
		int32 MatchedMacros = 0;
		int32 ExtraMacros = 0;
		// Structure list entries (variables, components, functions, defaults); each counts like a node
		int32 StructureEntries = 0;
		int32 MatchedStructure = 0;

		void Add(const FCounts& Other)
		{
			ExpectedNodes += Other.ExpectedNodes;
			ActualNodes += Other.ActualNodes;
			MatchedNodes += Other.MatchedNodes;
			ExpectedLinks += Other.ExpectedLinks;
			ActualLinks += Other.ActualLinks;
			MatchedLinks += Other.MatchedLinks;
			CheckedDefaults += Other.CheckedDefaults;
			MatchedDefaults += Other.MatchedDefaults;
			ExpectedMacros += Other.ExpectedMacros;
			MatchedMacros += Other.MatchedMacros;
			ExtraMacros += Other.ExtraMacros;
			StructureEntries += Other.StructureEntries;
			MatchedStructure += Other.MatchedStructure;
		}

		// Extras count against the score by dividing by the larger of the expected and actual counts
		double Score() const
		{
			const double Total = FMath::Max(ExpectedNodes, ActualNodes) + FMath::Max(ExpectedLinks, ActualLinks) + CheckedDefaults + StructureEntries;
			return Total > 0 ? (MatchedNodes + MatchedLinks + MatchedDefaults + MatchedStructure) / Total : 1.0;
		}

		void Write(FJsonObject& Json) const
		{
			Json.SetNumberField(TEXT("ExpectedNodes"), ExpectedNodes);
			Json.SetNumberField(TEXT("ActualNodes"), ActualNodes);
			Json.SetNumberField(TEXT("MatchedNodes"), MatchedNodes);
			Json.SetNumberField(TEXT("ExpectedLinks"), ExpectedLinks);
			Json.SetNumberField(TEXT("ActualLinks"), ActualLinks);
			Json.SetNumberField(TEXT("MatchedLinks"), MatchedLinks);
			Json.SetNumberField(TEXT("CheckedDefaults"), CheckedDefaults);
			Json.SetNumberField(TEXT("MatchedDefaults"), MatchedDefaults);
			Json.SetNumberField(TEXT("ExpectedMacros"), ExpectedMacros);
			Json.SetNumberField(TEXT("MatchedMacros"), MatchedMacros);
			Json.SetNumberField(TEXT("ExtraMacros"), ExtraMacros);
			Json.SetNumberField(TEXT("Score"), Score());
		}

		FString Summary() const
		{
			return FString::Printf(TEXT("nodes %d/%d (+%d extra), links %d/%d (+%d extra), defaults %d/%d, macros %d/%d (+%d false), score %.3f"),
				MatchedNodes, ExpectedNodes, ActualNodes - MatchedNodes,
				MatchedLinks, ExpectedLinks, ActualLinks - MatchedLinks,
				MatchedDefaults, CheckedDefaults,
				MatchedMacros, ExpectedMacros, ExtraMacros,
				Score());
		}
	};

	const TCHAR* MacroNodeClass = TEXT("K2Node_MacroInstance");

	FSnapGraph ReadGraph(const FJsonObject& Json)
	{
		FSnapGraph Graph;
		Graph.Name = Json.GetStringField(TEXT("Name"));
		Graph.Kind = Json.GetStringField(TEXT("Kind"));
		const TArray<TSharedPtr<FJsonValue>>* NodeValues = nullptr;
		if (Json.TryGetArrayField(TEXT("Nodes"), NodeValues))
		{
			for (const TSharedPtr<FJsonValue>& NodeValue : *NodeValues)
			{
				const TSharedPtr<FJsonObject> NodeJson = NodeValue->AsObject();
				FSnapNode& Node = Graph.Nodes.AddDefaulted_GetRef();
				Node.Id = NodeJson->GetStringField(TEXT("Id"));
				Node.Class = NodeJson->GetStringField(TEXT("Class"));
				Node.Identity = NodeJson->GetStringField(TEXT("Identity"));
				Node.Title = NodeJson->GetStringField(TEXT("Title"));
				const TArray<TSharedPtr<FJsonValue>>* PinValues = nullptr;
				if (NodeJson->TryGetArrayField(TEXT("Pins"), PinValues))
				{
					for (const TSharedPtr<FJsonValue>& PinValue : *PinValues)
					{
						const TSharedPtr<FJsonObject> PinJson = PinValue->AsObject();
						FSnapPin& Pin = Node.Pins.AddDefaulted_GetRef();
						Pin.Name = PinJson->GetStringField(TEXT("Name"));
						Pin.Dir = PinJson->GetStringField(TEXT("Dir"));
						Pin.Type = PinJson->GetStringField(TEXT("Type"));
						Pin.bHasDefault = PinJson->TryGetStringField(TEXT("Default"), Pin.Default);
						if (!PinJson->TryGetStringField(TEXT("Value"), Pin.Value))
						{
							Pin.Value = Pin.Default;
						}
						PinJson->TryGetStringArrayField(TEXT("Links"), Pin.Links);
					}
				}
				Graph.IdToIndex.Add(Node.Id, Graph.Nodes.Num() - 1);
			}
		}
		return Graph;
	}

	TArray<FSnapGraph> ReadGraphs(const FJsonObject& Root)
	{
		TArray<FSnapGraph> Graphs;
		const TArray<TSharedPtr<FJsonValue>>* GraphValues = nullptr;
		if (Root.TryGetArrayField(TEXT("Graphs"), GraphValues))
		{
			for (const TSharedPtr<FJsonValue>& GraphValue : *GraphValues)
			{
				Graphs.Add(ReadGraph(*GraphValue->AsObject()));
			}
		}
		return Graphs;
	}

	// Splits "N3.PinName" into a node index and pin name
	bool ParseLink(const FSnapGraph& Graph, const FString& Link, int32& OutNode, FString& OutPin)
	{
		FString NodeId;
		if (!Link.Split(TEXT("."), &NodeId, &OutPin))
		{
			return false;
		}
		const int32* Index = Graph.IdToIndex.Find(NodeId);
		OutNode = Index ? *Index : INDEX_NONE;
		return Index != nullptr;
	}

	uint64 HashString(const FString& Text)
	{
		return CityHash64(reinterpret_cast<const char*>(*Text), Text.Len() * sizeof(TCHAR));
	}

	// Numbers compare by value, so 1.5 and 1.500000 are the same default
	bool SameDefaultValue(const FString& A, const FString& B)
	{
		if (A == B)
		{
			return true;
		}
		if (A.IsNumeric() && B.IsNumeric())
		{
			return FMath::IsNearlyEqual(FCString::Atod(*A), FCString::Atod(*B), 1e-6);
		}
		return false;
	}

	// Palette spawners pick call node subclasses by function metadata; they still call the same function
	FString MatchClass(const FString& Class)
	{
		static const TSet<FString> CallFamily = {
			TEXT("K2Node_PromotableOperator"),
			TEXT("K2Node_CommutativeAssociativeBinaryOperator"),
			TEXT("K2Node_CallArrayFunction"),
			TEXT("K2Node_CallMaterialParameterCollectionFunction"),
			TEXT("K2Node_CallDataTableFunction"),
		};
		return CallFamily.Contains(Class) ? FString(TEXT("K2Node_CallFunction")) : Class;
	}

	// Node labels refined by their neighbourhood, so identical nodes are told apart by what they connect to
	TArray<TArray<uint64>> ComputeLabels(const FSnapGraph& Graph)
	{
		TArray<TArray<uint64>> Labels;
		TArray<uint64>& Base = Labels.AddDefaulted_GetRef();
		for (const FSnapNode& Node : Graph.Nodes)
		{
			Base.Add(HashString(MatchClass(Node.Class) + TEXT("|") + Node.Identity));
		}

		for (int32 Round = 1; Round <= RefinementRounds; ++Round)
		{
			const TArray<uint64>& Previous = Labels[Round - 1];
			TArray<uint64> Next;
			for (int32 NodeIndex = 0; NodeIndex < Graph.Nodes.Num(); ++NodeIndex)
			{
				TArray<FString> Parts;
				for (const FSnapPin& Pin : Graph.Nodes[NodeIndex].Pins)
				{
					for (const FString& Link : Pin.Links)
					{
						int32 Other = INDEX_NONE;
						FString OtherPin;
						if (ParseLink(Graph, Link, Other, OtherPin))
						{
							Parts.Add(FString::Printf(TEXT("%s>%s:%llu"), *Pin.Name, *OtherPin, Previous[Other]));
						}
					}
				}
				Parts.Sort();
				Next.Add(HashString(FString::Printf(TEXT("%llu|"), Previous[NodeIndex]) + FString::Join(Parts, TEXT(";"))));
			}
			Labels.Add(MoveTemp(Next));
		}
		return Labels;
	}

	// Pairs expected nodes with actual nodes, most refined labels first. Returns expected index -> actual index
	TMap<int32, int32> MatchNodes(const FSnapGraph& Expected, const FSnapGraph& Actual)
	{
		const TArray<TArray<uint64>> ExpectedLabels = ComputeLabels(Expected);
		const TArray<TArray<uint64>> ActualLabels = ComputeLabels(Actual);

		TMap<int32, int32> Matches;
		TSet<int32> UsedActual;
		for (int32 Round = RefinementRounds; Round >= 0; --Round)
		{
			TMap<uint64, TArray<int32>> FreeActual;
			for (int32 Index = 0; Index < Actual.Nodes.Num(); ++Index)
			{
				if (!UsedActual.Contains(Index))
				{
					FreeActual.FindOrAdd(ActualLabels[Round][Index]).Add(Index);
				}
			}
			for (int32 Index = 0; Index < Expected.Nodes.Num(); ++Index)
			{
				if (Matches.Contains(Index))
				{
					continue;
				}
				TArray<int32>* Candidates = FreeActual.Find(ExpectedLabels[Round][Index]);
				if (Candidates && Candidates->Num() > 0)
				{
					const int32 ActualIndex = (*Candidates)[0];
					Candidates->RemoveAt(0);
					Matches.Add(Index, ActualIndex);
					UsedActual.Add(ActualIndex);
				}
			}
		}
		return Matches;
	}

	// Output-to-input links as "from|fromPin|to|toPin" with node indices
	TSet<FString> CollectLinks(const FSnapGraph& Graph, const TFunction<int32(int32)>& MapNode)
	{
		TSet<FString> Links;
		for (int32 NodeIndex = 0; NodeIndex < Graph.Nodes.Num(); ++NodeIndex)
		{
			for (const FSnapPin& Pin : Graph.Nodes[NodeIndex].Pins)
			{
				if (Pin.Dir != TEXT("Out"))
				{
					continue;
				}
				for (const FString& Link : Pin.Links)
				{
					int32 Other = INDEX_NONE;
					FString OtherPin;
					if (ParseLink(Graph, Link, Other, OtherPin))
					{
						Links.Add(FString::Printf(TEXT("%d|%s|%d|%s"), MapNode(NodeIndex), *Pin.Name, MapNode(Other), *OtherPin));
					}
				}
			}
		}
		return Links;
	}

	TSharedRef<FJsonObject> DescribeNode(const FSnapNode& Node)
	{
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetStringField(TEXT("Id"), Node.Id);
		Json->SetStringField(TEXT("Class"), Node.Class);
		Json->SetStringField(TEXT("Identity"), Node.Identity);
		Json->SetStringField(TEXT("Title"), Node.Title);
		return Json;
	}

	TSharedRef<FJsonObject> CompareGraph(const FSnapGraph& Expected, const FSnapGraph& Actual, FCounts& OutCounts)
	{
		const TMap<int32, int32> Matches = MatchNodes(Expected, Actual);
		TSet<int32> MatchedActual;
		for (const TPair<int32, int32>& Match : Matches)
		{
			MatchedActual.Add(Match.Value);
		}

		FCounts Counts;
		Counts.ExpectedNodes = Expected.Nodes.Num();
		Counts.ActualNodes = Actual.Nodes.Num();
		Counts.MatchedNodes = Matches.Num();

		// Expected links are mapped into actual node indices, unmatched nodes map to unique negative indices
		const TSet<FString> ExpectedLinks = CollectLinks(Expected, [&Matches](int32 Index) { const int32* Mapped = Matches.Find(Index); return Mapped ? *Mapped : -1 - Index; });
		const TSet<FString> ActualLinks = CollectLinks(Actual, [](int32 Index) { return Index; });
		Counts.ExpectedLinks = ExpectedLinks.Num();
		Counts.ActualLinks = ActualLinks.Num();
		Counts.MatchedLinks = ExpectedLinks.Intersect(ActualLinks).Num();

		TArray<TSharedPtr<FJsonValue>> DefaultMismatches;
		for (const TPair<int32, int32>& Match : Matches)
		{
			const FSnapNode& ExpectedNode = Expected.Nodes[Match.Key];
			const FSnapNode& ActualNode = Actual.Nodes[Match.Value];
			for (const FSnapPin& ExpectedPin : ExpectedNode.Pins)
			{
				const FSnapPin* ActualPin = ActualNode.Pins.FindByPredicate([&ExpectedPin](const FSnapPin& Pin) { return Pin.Name == ExpectedPin.Name && Pin.Dir == ExpectedPin.Dir; });
				const bool bExpectedDefault = ExpectedPin.bHasDefault;
				const bool bActualDefault = ActualPin && ActualPin->bHasDefault;
				if (!bExpectedDefault && !bActualDefault)
				{
					continue;
				}
				++Counts.CheckedDefaults;
				if (ActualPin && SameDefaultValue(ExpectedPin.Value, ActualPin->Value))
				{
					++Counts.MatchedDefaults;
					continue;
				}
				TSharedRef<FJsonObject> Mismatch = MakeShared<FJsonObject>();
				Mismatch->SetStringField(TEXT("Node"), ExpectedNode.Title);
				Mismatch->SetStringField(TEXT("Pin"), ExpectedPin.Name);
				Mismatch->SetStringField(TEXT("Expected"), ExpectedPin.Value + (bExpectedDefault ? TEXT("") : TEXT(" (autogenerated)")));
				Mismatch->SetStringField(TEXT("Actual"), ActualPin ? ActualPin->Value + (bActualDefault ? TEXT("") : TEXT(" (autogenerated)")) : FString(TEXT("<no pin>")));
				DefaultMismatches.Add(MakeShared<FJsonValueObject>(Mismatch));
			}
		}

		// Defaults on expected nodes that were not reproduced at all are missed too
		for (int32 Index = 0; Index < Expected.Nodes.Num(); ++Index)
		{
			if (!Matches.Contains(Index))
			{
				for (const FSnapPin& ExpectedPin : Expected.Nodes[Index].Pins)
				{
					Counts.CheckedDefaults += ExpectedPin.bHasDefault ? 1 : 0;
				}
			}
		}

		for (int32 Index = 0; Index < Expected.Nodes.Num(); ++Index)
		{
			if (Expected.Nodes[Index].Class == MacroNodeClass)
			{
				++Counts.ExpectedMacros;
				if (Matches.Contains(Index))
				{
					++Counts.MatchedMacros;
				}
			}
		}
		for (int32 Index = 0; Index < Actual.Nodes.Num(); ++Index)
		{
			if (Actual.Nodes[Index].Class == MacroNodeClass && !MatchedActual.Contains(Index))
			{
				++Counts.ExtraMacros;
			}
		}

		TArray<TSharedPtr<FJsonValue>> Missing;
		for (int32 Index = 0; Index < Expected.Nodes.Num() && Missing.Num() < MaxListedNodes; ++Index)
		{
			if (!Matches.Contains(Index))
			{
				Missing.Add(MakeShared<FJsonValueObject>(DescribeNode(Expected.Nodes[Index])));
			}
		}
		TArray<TSharedPtr<FJsonValue>> Extra;
		for (int32 Index = 0; Index < Actual.Nodes.Num() && Extra.Num() < MaxListedNodes; ++Index)
		{
			if (!MatchedActual.Contains(Index))
			{
				Extra.Add(MakeShared<FJsonValueObject>(DescribeNode(Actual.Nodes[Index])));
			}
		}

		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetStringField(TEXT("Name"), Expected.Name);
		Json->SetStringField(TEXT("Kind"), Expected.Kind);
		Counts.Write(*Json);
		Json->SetArrayField(TEXT("MissingNodes"), Missing);
		Json->SetArrayField(TEXT("ExtraNodes"), Extra);
		Json->SetArrayField(TEXT("DefaultMismatches"), DefaultMismatches);
		OutCounts = Counts;
		return Json;
	}

	FCounts StructureCounts;

	// Compares an array of objects keyed by the given fields, listing missing and extra entries
	TSharedRef<FJsonObject> CompareKeyedList(const FJsonObject& Expected, const FJsonObject& Actual, const FString& Field, const TArray<FString>& KeyFields, int32& OutMismatches)
	{
		auto ReadKeys = [&Field, &KeyFields](const FJsonObject& Root)
		{
			TArray<FString> Keys;
			const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
			if (Root.TryGetArrayField(*Field, Values))
			{
				for (const TSharedPtr<FJsonValue>& Value : *Values)
				{
					if (Value->Type == EJson::String)
					{
						Keys.Add(Value->AsString());
						continue;
					}
					TArray<FString> Parts;
					for (const FString& KeyField : KeyFields)
					{
						Parts.Add(Value->AsObject()->GetStringField(KeyField));
					}
					Keys.Add(FString::Join(Parts, TEXT(" ")));
				}
			}
			return Keys;
		};

		const TArray<FString> ExpectedKeys = ReadKeys(Expected);
		const TArray<FString> ActualKeys = ReadKeys(Actual);
		TArray<TSharedPtr<FJsonValue>> Missing;
		TArray<TSharedPtr<FJsonValue>> Extra;
		for (const FString& Key : ExpectedKeys)
		{
			if (!ActualKeys.Contains(Key))
			{
				Missing.Add(MakeShared<FJsonValueString>(Key));
			}
		}
		for (const FString& Key : ActualKeys)
		{
			if (!ExpectedKeys.Contains(Key))
			{
				Extra.Add(MakeShared<FJsonValueString>(Key));
			}
		}

		OutMismatches += Missing.Num() + Extra.Num();
		StructureCounts.StructureEntries += ExpectedKeys.Num() + Extra.Num();
		StructureCounts.MatchedStructure += ExpectedKeys.Num() - Missing.Num();
		TSharedRef<FJsonObject> Json = MakeShared<FJsonObject>();
		Json->SetNumberField(TEXT("Expected"), ExpectedKeys.Num());
		Json->SetNumberField(TEXT("Actual"), ActualKeys.Num());
		Json->SetArrayField(TEXT("Missing"), Missing);
		Json->SetArrayField(TEXT("Extra"), Extra);
		return Json;
	}

	// Graph kinds whose contents cannot be recovered from cooked data, so they are not scored
	bool IsUnscoredKind(const FString& Kind)
	{
		return Kind == TEXT("Macro") || Kind == TEXT("Anim");
	}

	// ---- Layout checks on the rebuilt graph alone; the source layout is the author's and not compared

	constexpr int32 GroupedEventGap = 160;
	constexpr int32 BoundEventReach = 480;

	struct FLayoutNode
	{
		FString Id;
		FString Class;
		FString Identity;
		FString Title;
		FIntPoint Pos = FIntPoint::ZeroValue;
		FIntPoint Size = FIntPoint::ZeroValue;
		// (pin name, direction, type, linked "Node.Pin")
		TArray<TTuple<FString, FString, FString, TArray<FString>>> Pins;
		TMap<FString, int32> PinY;
		// Knot points of routed links, by "OutPin|Node.Pin"
		TMap<FString, TArray<FVector2D>> Via;

		bool IsEvent() const
		{
			return Class == TEXT("K2Node_Event") || Class == TEXT("K2Node_CustomEvent") || Class == TEXT("K2Node_ComponentBoundEvent");
		}
		bool HasExec() const
		{
			return Pins.ContainsByPredicate([](const auto& Pin) { return Pin.template Get<2>() == TEXT("exec"); });
		}
		FIntPoint Max() const
		{
			return Pos + Size;
		}
	};

	FIntPoint ReadPoint(const FJsonObject& Json, const TCHAR* Field)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (Json.TryGetArrayField(Field, Values) && Values->Num() == 2)
		{
			return FIntPoint((int32)(*Values)[0]->AsNumber(), (int32)(*Values)[1]->AsNumber());
		}
		return FIntPoint::ZeroValue;
	}

	void CheckGraphLayout(const FJsonObject& GraphJson, TArray<FString>& OutIssues)
	{
		const FString GraphName = GraphJson.GetStringField(TEXT("Name"));
		TArray<FLayoutNode> Nodes;
		TMap<FString, int32> Index;
		for (const TSharedPtr<FJsonValue>& Value : GraphJson.GetArrayField(TEXT("Nodes")))
		{
			const FJsonObject& NodeJson = *Value->AsObject();
			FLayoutNode& Node = Nodes.AddDefaulted_GetRef();
			Node.Id = NodeJson.GetStringField(TEXT("Id"));
			Node.Class = NodeJson.GetStringField(TEXT("Class"));
			Node.Identity = NodeJson.GetStringField(TEXT("Identity"));
			Node.Title = NodeJson.GetStringField(TEXT("Title"));
			Node.Pos = ReadPoint(NodeJson, TEXT("Pos"));
			Node.Size = ReadPoint(NodeJson, TEXT("Size"));
			for (const TSharedPtr<FJsonValue>& PinValue : NodeJson.GetArrayField(TEXT("Pins")))
			{
				const FJsonObject& PinJson = *PinValue->AsObject();
				TArray<FString> Links;
				PinJson.TryGetStringArrayField(TEXT("Links"), Links);
				Node.Pins.Emplace(PinJson.GetStringField(TEXT("Name")), PinJson.GetStringField(TEXT("Dir")), PinJson.GetStringField(TEXT("Type")), Links);
				Node.PinY.Add(PinJson.GetStringField(TEXT("Dir")) + PinJson.GetStringField(TEXT("Name")), (int32)PinJson.GetNumberField(TEXT("Y")));
				const TArray<TSharedPtr<FJsonValue>>* Routes = nullptr;
				if (PinJson.TryGetArrayField(TEXT("Via"), Routes))
				{
					for (const TSharedPtr<FJsonValue>& RouteValue : *Routes)
					{
						const FJsonObject& Route = *RouteValue->AsObject();
						TArray<FVector2D>& Points = Node.Via.Add(PinJson.GetStringField(TEXT("Name")) + TEXT("|") + Route.GetStringField(TEXT("Link")));
						for (const TSharedPtr<FJsonValue>& Point : Route.GetArrayField(TEXT("Points")))
						{
							const TArray<TSharedPtr<FJsonValue>>& XY = Point->AsArray();
							Points.Emplace(XY[0]->AsNumber(), XY[1]->AsNumber());
						}
					}
				}
			}
			Index.Add(Node.Id, Nodes.Num() - 1);
		}
		if (Nodes.Num() > 0 && Nodes[0].Size == FIntPoint::ZeroValue)
		{
			return; // snapshot without sizes
		}
		auto Name = [&GraphName](const FLayoutNode& Node) { return FString::Printf(TEXT("%s: '%s'"), *GraphName, *Node.Title.Replace(TEXT("\n"), TEXT(" "))); };
		auto LinkedNode = [&](const FString& Link) -> const FLayoutNode*
		{
			FString Id;
			FString Pin;
			const int32* Found = Link.Split(TEXT("."), &Id, &Pin) ? Index.Find(Id) : nullptr;
			return Found ? &Nodes[*Found] : nullptr;
		};

		for (int32 A = 0; A < Nodes.Num(); ++A)
		{
			for (int32 B = A + 1; B < Nodes.Num(); ++B)
			{
				const FLayoutNode& First = Nodes[A];
				const FLayoutNode& Second = Nodes[B];
				if (First.Pos.X < Second.Max().X && Second.Pos.X < First.Max().X && First.Pos.Y < Second.Max().Y && Second.Pos.Y < First.Max().Y)
				{
					OutIssues.Add(FString::Printf(TEXT("%s overlaps '%s'"), *Name(First), *Second.Title.Replace(TEXT("\n"), TEXT(" "))));
				}
			}
		}

		// Exec successors, to tell loops from wires that run backwards
		TMap<const FLayoutNode*, TArray<const FLayoutNode*>> ExecNext;
		for (const FLayoutNode& Node : Nodes)
		{
			for (const auto& Pin : Node.Pins)
			{
				if (Pin.template Get<1>() == TEXT("Out") && Pin.template Get<2>() == TEXT("exec"))
				{
					for (const FString& Link : Pin.template Get<3>())
					{
						if (const FLayoutNode* Next = LinkedNode(Link))
						{
							ExecNext.FindOrAdd(&Node).Add(Next);
						}
					}
				}
			}
		}
		auto Reaches = [&ExecNext](const FLayoutNode* From, const FLayoutNode* To)
		{
			TArray<const FLayoutNode*> Stack = { From };
			TSet<const FLayoutNode*> Seen;
			while (Stack.Num() > 0)
			{
				const FLayoutNode* Node = Stack.Pop();
				if (Node == To)
				{
					return true;
				}
				if (!Seen.Contains(Node))
				{
					Seen.Add(Node);
					Stack.Append(ExecNext.FindRef(Node));
				}
			}
			return false;
		};
		for (const TPair<const FLayoutNode*, TArray<const FLayoutNode*>>& Pair : ExecNext)
		{
			for (const FLayoutNode* Next : Pair.Value)
			{
				if (Next->Pos.X < Pair.Key->Max().X && !Reaches(Next, Pair.Key))
				{
					OutIssues.Add(FString::Printf(TEXT("%s runs backwards into '%s'"), *Name(*Pair.Key), *Next->Title.Replace(TEXT("\n"), TEXT(" "))));
				}
			}
		}

		// Exec wires drawn straight between their pins must not run through other nodes
		for (const FLayoutNode& Node : Nodes)
		{
			for (const auto& Pin : Node.Pins)
			{
				if (Pin.template Get<1>() != TEXT("Out") || Pin.template Get<2>() != TEXT("exec"))
				{
					continue;
				}
				for (const FString& Link : Pin.template Get<3>())
				{
					FString TargetId;
					FString TargetPin;
					Link.Split(TEXT("."), &TargetId, &TargetPin);
					const FLayoutNode* Target = LinkedNode(Link);
					if (!Target || Target->Pos.X < Node.Max().X)
					{
						continue;
					}
					TArray<FVector2D> Path = { FVector2D(Node.Max().X, Node.Pos.Y + Node.PinY.FindRef(TEXT("Out") + Pin.template Get<0>())) };
					Path.Append(Node.Via.FindRef(Pin.template Get<0>() + TEXT("|") + Link));
					Path.Add(FVector2D(Target->Pos.X, Target->Pos.Y + Target->PinY.FindRef(TEXT("In") + TargetPin)));
					for (const FLayoutNode& Other : Nodes)
					{
						if (&Other == &Node || &Other == Target)
						{
							continue;
						}
						const FBox2D Box(FVector2D(Other.Pos) + FVector2D(4, 4), FVector2D(Other.Max()) - FVector2D(4, 4));
						bool bCrosses = false;
						for (int32 Segment = 1; Segment < Path.Num() && !bCrosses; ++Segment)
						{
							for (int32 Step = 0; Step <= 32 && !bCrosses; ++Step)
							{
								bCrosses = Box.IsInside(FMath::Lerp(Path[Segment - 1], Path[Segment], Step / 32.0));
							}
						}
						if (bCrosses)
						{
							OutIssues.Add(FString::Printf(TEXT("%s: exec wire into '%s' runs through '%s'"), *Name(Node), *Target->Title, *Other.Title.Replace(TEXT("\n"), TEXT(" "))));
						}
					}
				}
			}
		}

		// Each further exec output of a node starts its own row, below what the outputs before it lead to
		for (const FLayoutNode& Node : Nodes)
		{
			int32 PreviousBottom = MIN_int32;
			FString PreviousPin;
			for (const auto& Pin : Node.Pins)
			{
				if (Pin.template Get<1>() != TEXT("Out") || Pin.template Get<2>() != TEXT("exec"))
				{
					continue;
				}
				int32 RowTop = MAX_int32;
				int32 RowBottom = MIN_int32;
				for (const FString& Link : Pin.template Get<3>())
				{
					const FLayoutNode* Target = LinkedNode(Link);
					int32 TargetInputs = 0;
					for (const auto& TargetPin : Target ? Target->Pins : decltype(Node.Pins)())
					{
						TargetInputs += TargetPin.template Get<1>() == TEXT("In") && TargetPin.template Get<2>() == TEXT("exec") ? TargetPin.template Get<3>().Num() : 0;
					}
					// A node several wires lead into belongs to the first row that reaches it
					if (Target && Target->Pos.X > Node.Pos.X && TargetInputs < 2)
					{
						RowTop = FMath::Min(RowTop, Target->Pos.Y);
						RowBottom = FMath::Max(RowBottom, Target->Max().Y);
					}
				}
				if (RowTop == MAX_int32)
				{
					continue;
				}
				if (PreviousBottom != MIN_int32 && RowTop < PreviousBottom)
				{
					OutIssues.Add(FString::Printf(TEXT("%s: output '%s' shares a row with '%s'"), *Name(Node), *Pin.template Get<0>(), *PreviousPin));
				}
				PreviousBottom = FMath::Max(PreviousBottom, RowBottom);
				PreviousPin = Pin.template Get<0>();
			}
		}

		// Events that lead straight into the same node sit together
		for (const FLayoutNode& Node : Nodes)
		{
			TArray<const FLayoutNode*> Events;
			for (const auto& Pin : Node.Pins)
			{
				if (Pin.template Get<1>() == TEXT("In") && Pin.template Get<2>() == TEXT("exec"))
				{
					for (const FString& Link : Pin.template Get<3>())
					{
						const FLayoutNode* Source = LinkedNode(Link);
						if (Source && Source->IsEvent())
						{
							Events.AddUnique(Source);
						}
					}
				}
			}
			Events.Sort([](const FLayoutNode& A, const FLayoutNode& B) { return A.Pos.Y < B.Pos.Y; });
			for (int32 Event = 1; Event < Events.Num(); ++Event)
			{
				const int32 Gap = Events[Event]->Pos.Y - Events[Event - 1]->Max().Y;
				if (Gap > GroupedEventGap || FMath::Abs(Events[Event]->Pos.X - Events[Event - 1]->Pos.X) > GroupedEventGap)
				{
					OutIssues.Add(FString::Printf(TEXT("%s and '%s' both lead into '%s' but are apart"), *Name(*Events[Event - 1]), *Events[Event]->Title, *Node.Title));
				}
			}
		}

		// Events bound to a delegate sit under the node that binds them
		auto CheckBound = [&](const FLayoutNode& Event, const FLayoutNode& Binder)
		{
			const bool bNear = Event.Pos.X >= Binder.Pos.X - GroupedEventGap && Event.Pos.X <= Binder.Max().X + GroupedEventGap
				&& Event.Pos.Y >= Binder.Max().Y - 16 && Event.Pos.Y <= Binder.Max().Y + BoundEventReach;
			if (!bNear)
			{
				OutIssues.Add(FString::Printf(TEXT("%s is not under '%s', which binds it"), *Name(Event), *Binder.Title));
			}
		};
		for (const FLayoutNode& Node : Nodes)
		{
			const bool bCreateDelegate = Node.Class == TEXT("K2Node_CreateDelegate");
			if (!Node.IsEvent() && !bCreateDelegate)
			{
				continue;
			}
			const FLayoutNode* Event = &Node;
			if (bCreateDelegate)
			{
				const FString FunctionName = Node.Identity.RightChop(FCString::Strlen(TEXT("CreateDelegate:")));
				Event = Nodes.FindByPredicate([&FunctionName](const FLayoutNode& Other) { return Other.Class == TEXT("K2Node_CustomEvent") && Other.Identity == FunctionName; });
			}
			for (const auto& Pin : Node.Pins)
			{
				if (!Event || Pin.template Get<1>() != TEXT("Out") || Pin.template Get<2>().StartsWith(TEXT("exec")) || !Pin.template Get<2>().Contains(TEXT("delegate")))
				{
					continue;
				}
				for (const FString& Link : Pin.template Get<3>())
				{
					const FLayoutNode* Binder = LinkedNode(Link);
					if (Binder && Binder->HasExec())
					{
						CheckBound(*Event, *Binder);
					}
				}
			}
		}
	}

	TSharedRef<FJsonObject> CheckLayout(const FJsonObject& Actual, int32& OutViolations)
	{
		TArray<FString> Issues;
		const TArray<TSharedPtr<FJsonValue>>* Graphs = nullptr;
		if (Actual.TryGetArrayField(TEXT("Graphs"), Graphs))
		{
			for (const TSharedPtr<FJsonValue>& Graph : *Graphs)
			{
				CheckGraphLayout(*Graph->AsObject(), Issues);
			}
		}
		OutViolations = Issues.Num();
		TSharedRef<FJsonObject> Layout = MakeShared<FJsonObject>();
		Layout->SetNumberField(TEXT("Violations"), Issues.Num());
		TArray<TSharedPtr<FJsonValue>> IssueValues;
		for (const FString& Issue : Issues)
		{
			IssueValues.Add(MakeShared<FJsonValueString>(Issue));
		}
		Layout->SetArrayField(TEXT("Issues"), IssueValues);
		return Layout;
	}
}

TSharedRef<FJsonObject> CompareSnapshots(const FJsonObject& Expected, const FJsonObject& Actual, FString& OutSummary)
{
	TSharedRef<FJsonObject> Report = MakeShared<FJsonObject>();
	Report->SetStringField(TEXT("Expected"), Expected.GetStringField(TEXT("Blueprint")));
	Report->SetStringField(TEXT("Actual"), Actual.GetStringField(TEXT("Blueprint")));

	int32 StructureMismatches = 0;
	StructureCounts = FCounts();
	TSharedRef<FJsonObject> Structure = MakeShared<FJsonObject>();
	const FString ExpectedParent = Expected.GetStringField(TEXT("ParentClass"));
	const FString ActualParent = Actual.GetStringField(TEXT("ParentClass"));
	Structure->SetStringField(TEXT("ExpectedParent"), ExpectedParent);
	Structure->SetStringField(TEXT("ActualParent"), ActualParent);
	StructureMismatches += ExpectedParent != ActualParent ? 1 : 0;
	StructureCounts.StructureEntries += 1;
	StructureCounts.MatchedStructure += ExpectedParent == ActualParent ? 1 : 0;
	Structure->SetObjectField(TEXT("Interfaces"), CompareKeyedList(Expected, Actual, TEXT("Interfaces"), {}, StructureMismatches));
	Structure->SetObjectField(TEXT("Variables"), CompareKeyedList(Expected, Actual, TEXT("Variables"), { TEXT("Name"), TEXT("Type") }, StructureMismatches));
	Structure->SetObjectField(TEXT("Components"), CompareKeyedList(Expected, Actual, TEXT("Components"), { TEXT("Name"), TEXT("Class"), TEXT("Parent") }, StructureMismatches));
	Structure->SetObjectField(TEXT("ComponentDefaults"), CompareKeyedList(Expected, Actual, TEXT("ComponentDefaults"), { TEXT("Name"), TEXT("Value") }, StructureMismatches));
	Structure->SetObjectField(TEXT("InheritedComponents"), CompareKeyedList(Expected, Actual, TEXT("InheritedComponents"), { TEXT("Name"), TEXT("Value") }, StructureMismatches));
	Structure->SetObjectField(TEXT("Functions"), CompareKeyedList(Expected, Actual, TEXT("Functions"), { TEXT("Name"), TEXT("Signature") }, StructureMismatches));
	Structure->SetObjectField(TEXT("ClassDefaults"), CompareKeyedList(Expected, Actual, TEXT("ClassDefaults"), { TEXT("Name"), TEXT("Value") }, StructureMismatches));
	Structure->SetNumberField(TEXT("Mismatches"), StructureMismatches);
	Report->SetObjectField(TEXT("Structure"), Structure);

	const TArray<FSnapGraph> ExpectedGraphs = ReadGraphs(Expected);
	const TArray<FSnapGraph> ActualGraphs = ReadGraphs(Actual);

	FCounts Totals;
	Totals.Add(StructureCounts);
	TArray<TSharedPtr<FJsonValue>> GraphReports;
	TArray<TSharedPtr<FJsonValue>> Unscored;
	TSet<int32> PairedActual;
	for (const FSnapGraph& ExpectedGraph : ExpectedGraphs)
	{
		if (IsUnscoredKind(ExpectedGraph.Kind))
		{
			Unscored.Add(MakeShared<FJsonValueString>(ExpectedGraph.Kind + TEXT(" ") + ExpectedGraph.Name));
			continue;
		}

		const int32 ActualIndex = ActualGraphs.IndexOfByPredicate([&ExpectedGraph](const FSnapGraph& Graph) { return Graph.Kind == ExpectedGraph.Kind && Graph.Name == ExpectedGraph.Name; });
		FSnapGraph Empty;
		Empty.Name = ExpectedGraph.Name;
		Empty.Kind = ExpectedGraph.Kind;
		const FSnapGraph& ActualGraph = ActualIndex != INDEX_NONE ? ActualGraphs[ActualIndex] : Empty;
		if (ActualIndex != INDEX_NONE)
		{
			PairedActual.Add(ActualIndex);
		}

		FCounts Counts;
		TSharedRef<FJsonObject> GraphReport = CompareGraph(ExpectedGraph, ActualGraph, Counts);
		GraphReport->SetBoolField(TEXT("ActualGraphFound"), ActualIndex != INDEX_NONE);
		GraphReports.Add(MakeShared<FJsonValueObject>(GraphReport));
		Totals.Add(Counts);
	}

	TArray<TSharedPtr<FJsonValue>> ExtraGraphs;
	for (int32 Index = 0; Index < ActualGraphs.Num(); ++Index)
	{
		const FSnapGraph& ActualGraph = ActualGraphs[Index];
		if (PairedActual.Contains(Index) || IsUnscoredKind(ActualGraph.Kind))
		{
			continue;
		}
		ExtraGraphs.Add(MakeShared<FJsonValueString>(ActualGraph.Kind + TEXT(" ") + ActualGraph.Name));
		FSnapGraph Empty;
		FCounts Counts;
		CompareGraph(Empty, ActualGraph, Counts);
		Totals.Add(Counts);
	}

	Report->SetArrayField(TEXT("Graphs"), GraphReports);
	Report->SetArrayField(TEXT("ExtraGraphs"), ExtraGraphs);
	Report->SetArrayField(TEXT("UnscoredGraphs"), Unscored);
	TSharedRef<FJsonObject> TotalsJson = MakeShared<FJsonObject>();
	Totals.Write(*TotalsJson);
	TotalsJson->SetNumberField(TEXT("StructureMismatches"), StructureMismatches);
	int32 LayoutViolations = 0;
	Report->SetObjectField(TEXT("Layout"), CheckLayout(Actual, LayoutViolations));
	TotalsJson->SetNumberField(TEXT("LayoutViolations"), LayoutViolations);
	Report->SetObjectField(TEXT("Totals"), TotalsJson);

	OutSummary = Totals.Summary() + FString::Printf(TEXT(", structure mismatches %d, layout violations %d"), StructureMismatches, LayoutViolations);
	Report->SetStringField(TEXT("Summary"), OutSummary);
	return Report;
}
}
