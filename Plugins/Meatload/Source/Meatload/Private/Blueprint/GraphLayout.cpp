// Layered layout of rebuilt graphs; execution runs left to right and pure inputs sit in the column before their consumer

#include "Blueprint/GraphLayout.h"
#include "MeatloadCompat.h"

#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_CustomEvent.h"
#include "K2Node_Event.h"
#include "K2Node.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_Knot.h"
#include "K2Node_VariableGet.h"

namespace UE::Meatload
{
namespace
{
	constexpr int32 GapX = 64;
	constexpr int32 GapY = 36;
	constexpr int32 PureGapY = 24;
	constexpr int32 RowGapY = 84;
	constexpr int32 ClusterGapY = 192;
	constexpr int32 WireHalfHeight = 16;
	constexpr int32 TitleHeight = 36;
	constexpr int32 SubtitleHeight = 18;
	constexpr int32 TitleCharWidth = 8;
	constexpr int32 CharWidth = 7;
	constexpr int32 PinRowHeight = 26;
	constexpr int32 PinTop = 8;
	constexpr int32 CompactCharWidth = 18;
	constexpr int32 Grid = 16;

	int32 Snap(int32 Value)
	{
		return FMath::RoundToInt((float)Value / Grid) * Grid;
	}

	bool IsExecPin(const UEdGraphPin* Pin)
	{
		return Pin->PinType.PinCategory == UEdGraphSchema_K2::PC_Exec;
	}

	bool HasExecPins(const UEdGraphNode* Node)
	{
		return Node->Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return IsExecPin(Pin); });
	}

	// Variable getters without exec pins are drawn as a single pill
	bool IsVariablePill(const UEdGraphNode* Node)
	{
		return Node->IsA<UK2Node_VariableGet>() && !HasExecPins(Node);
	}

	// Operators and other compact nodes have a large centred title and no title bar
	bool IsCompact(const UEdGraphNode* Node)
	{
		const UK2Node* K2Node = Cast<UK2Node>(Node);
		return IsVariablePill(Node) || (K2Node && K2Node->ShouldDrawCompact());
	}

	// Width of the editable default shown next to an unlinked input pin
	// Gameplay tag pins show their tags on lines of their own below the label, sized to the tag text
	bool GetTagDefault(const UEdGraphPin* Pin, int32& OutWidth, int32& OutRows)
	{
		const UObject* Struct = Pin->PinType.PinSubCategoryObject.Get();
		if (Pin->PinType.PinCategory != UEdGraphSchema_K2::PC_Struct || !Struct || Pin->LinkedTo.Num() > 0 || Pin->Direction != EGPD_Input
			|| (Struct->GetFName() != TEXT("GameplayTag") && Struct->GetFName() != TEXT("GameplayTagContainer")))
		{
			return false;
		}
		const FString Default = Pin->GetDefaultAsString();
		int32 Longest = 0;
		int32 Count = 0;
		for (int32 Start = Default.Find(TEXT("TagName=\"")); Start != INDEX_NONE; Start = Default.Find(TEXT("TagName=\""), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start + 1))
		{
			const int32 NameStart = Start + 9;
			const int32 End = Default.Find(TEXT("\""), ESearchCase::CaseSensitive, ESearchDir::FromStart, NameStart);
			Longest = FMath::Max(Longest, (End == INDEX_NONE ? Default.Len() : End) - NameStart);
			++Count;
		}
		OutWidth = FMath::Max(Longest * 6 + 40, 96);
		OutRows = FMath::Max(Count, 1);
		return true;
	}

	// Pin rows below a pin's own, taken by tags shown under earlier pins on the same side
	int32 GetExtraRowsBefore(const UEdGraphPin* Pin)
	{
		int32 Extra = 0;
		for (const UEdGraphPin* Other : Pin->GetOwningNode()->Pins)
		{
			if (Other == Pin)
			{
				break;
			}
			int32 Width = 0;
			int32 Rows = 0;
			if (!Other->bHidden && Other->Direction == Pin->Direction && GetTagDefault(Other, Width, Rows))
			{
				Extra += Rows;
			}
		}
		return Extra;
	}

	int32 DefaultValueWidth(const UEdGraphPin* Pin)
	{
		if (Pin->LinkedTo.Num() > 0 || IsExecPin(Pin) || Pin->PinType.IsContainer() || Pin->Direction != EGPD_Input)
		{
			return 0;
		}
		const FName Category = Pin->PinType.PinCategory;
		if (Category == UEdGraphSchema_K2::PC_Boolean)
		{
			return 28;
		}
		if (Category == UEdGraphSchema_K2::PC_Object || Category == UEdGraphSchema_K2::PC_Class || Category == UEdGraphSchema_K2::PC_SoftObject
			|| Category == UEdGraphSchema_K2::PC_SoftClass || Category == UEdGraphSchema_K2::PC_Interface)
		{
			return Pin->GetDefaultAsString().IsEmpty() ? 56 : 200;
		}
		if (Category == UEdGraphSchema_K2::PC_Byte && Pin->PinType.PinSubCategoryObject.IsValid())
		{
			return 150;
		}
		if (Category == UEdGraphSchema_K2::PC_Struct)
		{
			return 220;
		}
		return FMath::Clamp(Pin->GetDefaultAsString().Len(), 3, 28) * CharWidth + 32;
	}

	struct FNodeInfo
	{
		FIntPoint Size = FIntPoint::ZeroValue;
		bool bExec = false;
		int32 Order = 0;
		int32 Rank = MAX_int32;
		int32 Layer = 0;
		int32 PureDepth = INDEX_NONE;
		int32 Cluster = INDEX_NONE;
		int32 Y = 0;
		bool bLayered = false;
	};

	class FLayout
	{
	public:
		FLayout(const TArray<UEdGraphNode*>& Roots, const TArray<UEdGraphNode*>& Nodes)
		{
			for (UEdGraphNode* Node : Roots)
			{
				Add(Node);
			}
			for (UEdGraphNode* Node : Nodes)
			{
				Add(Node);
			}
			FindAnchors();
		}

		void Run(int32 StartY)
		{
			TArray<TArray<UEdGraphNode*>> Clusters = FindClusters();
			int32 Y = StartY;
			FitTop = StartY;
			for (TArray<UEdGraphNode*>& Cluster : Clusters)
			{
				Y = FMath::Max(Y, LayoutCluster(Cluster, Y) + ClusterGapY);
			}
		}

	private:
		void Add(UEdGraphNode* Node)
		{
			if (!Node || Info.Contains(Node))
			{
				return;
			}
			FNodeInfo& NodeInfo = Info.Add(Node);
			NodeInfo.Size = EstimateNodeSize(Node);
			NodeInfo.bExec = HasExecPins(Node);
			NodeInfo.Order = Ordered.Add(Node);
		}

		template<typename FuncType>
		void ForEachLinked(const UEdGraphNode* Node, EEdGraphPinDirection Direction, bool bExec, FuncType&& Func) const
		{
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->Direction != Direction || IsExecPin(Pin) != bExec)
				{
					continue;
				}
				for (UEdGraphPin* Linked : Pin->LinkedTo)
				{
					if (Info.Contains(Linked->GetOwningNode()))
					{
						Func(Pin, Linked);
					}
				}
			}
		}

		// The exec node that takes a delegate value, following pure nodes that pass it on
		UEdGraphNode* FindDelegateConsumer(const UEdGraphPin* Output) const
		{
			for (int32 Depth = 0; Output && Depth < 8; ++Depth)
			{
				const UEdGraphPin* Next = nullptr;
				for (const UEdGraphPin* Linked : Output->LinkedTo)
				{
					UEdGraphNode* Consumer = Linked->GetOwningNode();
					if (!Info.Contains(Consumer))
					{
						continue;
					}
					if (Info[Consumer].bExec)
					{
						return Consumer;
					}
					UEdGraphPin* const* Forward = Consumer->Pins.FindByPredicate([](const UEdGraphPin* Pin) { return Pin->Direction == EGPD_Output && Pin->LinkedTo.Num() > 0; });
					Next = Forward ? *Forward : nullptr;
				}
				Output = Next;
			}
			return nullptr;
		}

		// Events bound to a delegate go under the node that binds them
		void FindAnchors()
		{
			TMap<FName, UEdGraphNode*> EventsByName;
			for (UEdGraphNode* Node : Ordered)
			{
				if (const UK2Node_CustomEvent* CustomEvent = Cast<UK2Node_CustomEvent>(Node))
				{
					EventsByName.Add(CustomEvent->CustomFunctionName, Node);
				}
			}
			for (UEdGraphNode* Node : Ordered)
			{
				if (Node->IsA<UK2Node_Event>())
				{
					const UEdGraphPin* DelegatePin = Node->FindPin(UK2Node_Event::DelegateOutputName, EGPD_Output);
					if (UEdGraphNode* Consumer = DelegatePin ? FindDelegateConsumer(DelegatePin) : nullptr)
					{
						Anchors.Add(Node, Consumer);
					}
				}
				else if (const UK2Node_CreateDelegate* CreateDelegate = Cast<UK2Node_CreateDelegate>(Node))
				{
					UEdGraphNode* const* Event = EventsByName.Find(CreateDelegate->GetFunctionName());
					UEdGraphNode* Consumer = Event && !Anchors.Contains(*Event) ? FindDelegateConsumer(CreateDelegate->GetDelegateOutPin()) : nullptr;
					if (Consumer)
					{
						Anchors.Add(*Event, Consumer);
					}
				}
			}
		}

		TArray<TArray<UEdGraphNode*>> FindClusters()
		{
			TArray<TArray<UEdGraphNode*>> Clusters;
			for (UEdGraphNode* Start : Ordered)
			{
				if (Info[Start].Cluster != INDEX_NONE)
				{
					continue;
				}
				const int32 ClusterIndex = Clusters.AddDefaulted();
				TArray<UEdGraphNode*> Stack = { Start };
				Info[Start].Cluster = ClusterIndex;
				while (Stack.Num() > 0)
				{
					UEdGraphNode* Node = Stack.Pop(EAllowShrinking::No);
					Clusters[ClusterIndex].Add(Node);
					TArray<UEdGraphNode*> Neighbours;
					for (const UEdGraphPin* Pin : Node->Pins)
					{
						for (const UEdGraphPin* Linked : Pin->LinkedTo)
						{
							Neighbours.Add(Linked->GetOwningNode());
						}
					}
					if (UEdGraphNode** Anchor = Anchors.Find(Node))
					{
						Neighbours.Add(*Anchor);
					}
					for (const TPair<UEdGraphNode*, UEdGraphNode*>& Pair : Anchors)
					{
						if (Pair.Value == Node)
						{
							Neighbours.Add(Pair.Key);
						}
					}
					for (UEdGraphNode* Neighbour : Neighbours)
					{
						FNodeInfo* NeighbourInfo = Info.Find(Neighbour);
						if (NeighbourInfo && NeighbourInfo->Cluster == INDEX_NONE)
						{
							NeighbourInfo->Cluster = ClusterIndex;
							Stack.Add(Neighbour);
						}
					}
				}
				Clusters[ClusterIndex].Sort([this](const UEdGraphNode& A, const UEdGraphNode& B) { return Info[&A].Order < Info[&B].Order; });
			}
			return Clusters;
		}

		// Columns a node's chain of pure inputs needs before it
		int32 GetPureDepth(UEdGraphNode* Node)
		{
			FNodeInfo& NodeInfo = Info[Node];
			if (NodeInfo.PureDepth != INDEX_NONE)
			{
				return NodeInfo.PureDepth;
			}
			NodeInfo.PureDepth = 0;
			int32 Depth = 0;
			ForEachLinked(Node, EGPD_Input, false, [&](UEdGraphPin*, UEdGraphPin* Linked)
			{
				UEdGraphNode* Source = Linked->GetOwningNode();
				if (!Info[Source].bExec)
				{
					Depth = FMath::Max(Depth, 1 + GetPureDepth(Source));
				}
			});
			Info[Node].PureDepth = Depth;
			return Depth;
		}

		struct FEdge
		{
			UEdGraphNode* From;
			UEdGraphNode* To;
			int32 Weight;
		};

		// Exec links plus anchor links, without the links that close a loop
		TArray<FEdge> GetExecEdges(const TArray<UEdGraphNode*>& ExecNodes)
		{
			TArray<FEdge> Edges;
			TMultiMap<UEdGraphNode*, FEdge> Outgoing;
			for (UEdGraphNode* Node : ExecNodes)
			{
				ForEachLinked(Node, EGPD_Output, true, [&](UEdGraphPin*, UEdGraphPin* Linked)
				{
					UEdGraphNode* Next = Linked->GetOwningNode();
					Outgoing.Add(Node, { Node, Next, 1 + GetPureDepth(Next) });
				});
			}
			for (const TPair<UEdGraphNode*, UEdGraphNode*>& Pair : Anchors)
			{
				if (ExecNodes.Contains(Pair.Key))
				{
					Outgoing.Add(Pair.Value, { Pair.Value, Pair.Key, 0 });
				}
			}

			// Depth first from the entries, in pin order; also ranks nodes so branches keep their pin order
			TSet<UEdGraphNode*> Done;
			TSet<UEdGraphNode*> OnStack;
			int32 NextRank = 0;
			TFunction<void(UEdGraphNode*)> Visit = [&](UEdGraphNode* Node)
			{
				Done.Add(Node);
				OnStack.Add(Node);
				Info[Node].Rank = NextRank++;
				TArray<FEdge> Out;
				Outgoing.MultiFind(Node, Out, true);
				for (const FEdge& Edge : Out)
				{
					if (OnStack.Contains(Edge.To))
					{
						continue;
					}
					Edges.Add(Edge);
					if (!Done.Contains(Edge.To))
					{
						Visit(Edge.To);
					}
				}
				OnStack.Remove(Node);
			};
			for (UEdGraphNode* Node : ExecNodes)
			{
				bool bHasInput = Anchors.Contains(Node);
				ForEachLinked(Node, EGPD_Input, true, [&](UEdGraphPin*, UEdGraphPin*) { bHasInput = true; });
				if (!bHasInput && !Done.Contains(Node))
				{
					Visit(Node);
				}
			}
			for (UEdGraphNode* Node : ExecNodes)
			{
				if (!Done.Contains(Node))
				{
					Visit(Node);
				}
			}
			return Edges;
		}

		void AssignExecLayers(const TArray<UEdGraphNode*>& ExecNodes)
		{
			const TArray<FEdge> Edges = GetExecEdges(ExecNodes);
			TMap<UEdGraphNode*, int32> InDegree;
			for (UEdGraphNode* Node : ExecNodes)
			{
				InDegree.Add(Node, 0);
				Info[Node].Layer = GetPureDepth(Node);
			}
			for (const FEdge& Edge : Edges)
			{
				++InDegree[Edge.To];
			}
			// Longest path, in topological order
			TArray<UEdGraphNode*> Queue;
			for (UEdGraphNode* Node : ExecNodes)
			{
				if (InDegree[Node] == 0)
				{
					Queue.Add(Node);
				}
			}
			TArray<UEdGraphNode*> Topological;
			for (int32 Index = 0; Index < Queue.Num(); ++Index)
			{
				UEdGraphNode* Node = Queue[Index];
				Topological.Add(Node);
				for (const FEdge& Edge : Edges)
				{
					if (Edge.From != Node)
					{
						continue;
					}
					Info[Edge.To].Layer = FMath::Max(Info[Edge.To].Layer, Info[Node].Layer + Edge.Weight);
					if (--InDegree[Edge.To] == 0)
					{
						Queue.Add(Edge.To);
					}
				}
			}
			// Entry events that only feed a later node move up to it, so several events into one node end up side by side
			for (UEdGraphNode* Node : ExecNodes)
			{
				if (Node->IsA<UK2Node_FunctionEntry>() || Anchors.Contains(Node) || Edges.ContainsByPredicate([Node](const FEdge& Edge) { return Edge.To == Node; }))
				{
					continue;
				}
				int32 Latest = MAX_int32;
				for (const FEdge& Edge : Edges)
				{
					if (Edge.From == Node)
					{
						Latest = FMath::Min(Latest, Info[Edge.To].Layer - Edge.Weight);
					}
				}
				if (Latest != MAX_int32 && Latest > Info[Node].Layer)
				{
					Info[Node].Layer = Latest;
				}
			}
		}

		// Pure nodes go one column before their earliest consumer
		int32 GetPureLayer(UEdGraphNode* Node, TSet<UEdGraphNode*>& Visiting)
		{
			FNodeInfo& NodeInfo = Info[Node];
			if (NodeInfo.bExec || NodeInfo.bLayered)
			{
				return NodeInfo.Layer;
			}
			if (Visiting.Contains(Node))
			{
				return 0;
			}
			Visiting.Add(Node);
			int32 Earliest = MAX_int32;
			ForEachLinked(Node, EGPD_Output, false, [&](UEdGraphPin*, UEdGraphPin* Linked)
			{
				Earliest = FMath::Min(Earliest, GetPureLayer(Linked->GetOwningNode(), Visiting));
			});
			Visiting.Remove(Node);
			FNodeInfo& Result = Info[Node];
			Result.Layer = Earliest == MAX_int32 ? 0 : Earliest - 1;
			Result.bLayered = true;
			return Result.Layer;
		}

		// Places Node at the first free spot at or below Desired in its column
		void PlaceInColumn(UEdGraphNode* Node, int32 Desired, TArray<FIntPoint>& Column, int32 Gap)
		{
			const int32 Height = Info[Node].Size.Y;
			int32 Y = Desired;
			for (bool bMoved = true; bMoved;)
			{
				bMoved = false;
				for (const FIntPoint& Span : Column)
				{
					if (Y < Span.Y + Gap && Y + Height + Gap > Span.X)
					{
						Y = Span.Y + Gap;
						bMoved = true;
					}
				}
			}
			Info[Node].Y = Y;
			Column.Add(FIntPoint(Y, Y + Height));
		}

		bool HasExecInput(const UEdGraphNode* Node) const
		{
			bool bHasInput = false;
			ForEachLinked(Node, EGPD_Input, true, [&bHasInput](UEdGraphPin*, UEdGraphPin*) { bHasInput = true; });
			return bHasInput;
		}

		// Keeps pure nodes off an exec wire that crosses the columns between two exec nodes
		void ReserveWire(int32 FromLayer, int32 ToLayer, int32 WireY)
		{
			for (int32 Layer = FromLayer + 1; Layer < ToLayer; ++Layer)
			{
				Columns[Layer].Add(FIntPoint(WireY - WireHalfHeight, WireY + WireHalfHeight));
			}
		}

		// Pure inputs go in the columns before their consumer, as close to the pin they feed as the column allows; returns the bottom used
		int32 PlacePureInputs(UEdGraphNode* Node)
		{
			int32 Bottom = Info[Node].Y + Info[Node].Size.Y;
			ForEachLinked(Node, EGPD_Input, false, [&](UEdGraphPin* Pin, UEdGraphPin* Linked)
			{
				UEdGraphNode* Source = Linked->GetOwningNode();
				if (Info[Source].bExec || Placed.Contains(Source))
				{
					return;
				}
				PlaceInColumn(Source, Info[Node].Y + EstimatePinOffset(Pin) - EstimatePinOffset(Linked), Columns[Info[Source].Layer], PureGapY);
				Placed.Add(Source);
				Bottom = FMath::Max(Bottom, PlacePureInputs(Source));
			});
			return Bottom;
		}

		// Places an exec node and everything it leads to. The first exec output continues the row; each further output
		// (else, not valid, later sequence outputs, loop completion) starts a new row below all the rows before it.
		int32 PlaceExecTree(UEdGraphNode* Node, int32 DesiredY, int32 FromLayer, const UEdGraphPin* InPin)
		{
			FNodeInfo& NodeInfo = Info[Node];
			PlaceExecNode(Node, DesiredY, FromLayer, InPin);
			Placed.Add(Node);
			if (InPin)
			{
				ReserveWire(FromLayer, NodeInfo.Layer, NodeInfo.Y + EstimatePinOffset(InPin));
			}
			int32 Bottom = PlacePureInputs(Node);

			bool bFirstRow = true;
			auto PlaceBoundEvents = [&]()
			{
				for (const TPair<UEdGraphNode*, UEdGraphNode*>& Pair : Anchors)
				{
					if (Pair.Value == Node && !Placed.Contains(Pair.Key))
					{
						const int32 Below = Info[Node].Y + Info[Node].Size.Y + GapY;
						Bottom = FMath::Max(Bottom, PlaceExecTree(Pair.Key, Below, Info[Node].Layer, nullptr));
					}
				}
			};
			for (UEdGraphPin* Pin : Node->Pins)
			{
				if (Pin->Direction != EGPD_Output || !IsExecPin(Pin))
				{
					continue;
				}
				for (UEdGraphPin* Linked : Pin->LinkedTo)
				{
					UEdGraphNode* Next = Linked->GetOwningNode();
					const FNodeInfo* NextInfo = Info.Find(Next);
					if (!NextInfo || NextInfo->Layer <= Info[Node].Layer)
					{
						continue;
					}
					const int32 SourceY = Info[Node].Y + EstimatePinOffset(Pin);
					if (Placed.Contains(Next))
					{
						// A node several rows lead into: run along this row, then up or down just before it
						if (FMath::Abs(SourceY - (NextInfo->Y + EstimatePinOffset(Linked))) > Grid)
						{
							if (IsBandFree(Info[Node].Layer, NextInfo->Layer, SourceY))
							{
								ReserveWire(Info[Node].Layer, NextInfo->Layer, SourceY);
								Routes.Add({ Pin, Linked, false });
							}
							else
							{
								// This row is taken further along: use a lane below everything placed from here so far
								const int32 LaneY = Bottom + RowGapY / 2;
								ReserveWire(Info[Node].Layer, NextInfo->Layer, LaneY);
								Bottom = LaneY + WireHalfHeight;
								Routes.Add({ Pin, Linked, false, LaneY });
							}
						}
						continue;
					}
					const int32 RowBottom = bFirstRow ? PlaceExecTree(Next, SourceY - EstimatePinOffset(Linked), Info[Node].Layer, Linked)
						: PlaceRowCompact(Next, Bottom + RowGapY, Info[Node].Layer, Linked, Info[Node].Layer);
					Bottom = FMath::Max(Bottom, RowBottom);
					// A row started lower down: drop just after this node, then run along the row
					if (Info[Next].Layer > Info[Node].Layer + 1 && FMath::Abs(SourceY - (Info[Next].Y + EstimatePinOffset(Linked))) > PinRowHeight)
					{
						Routes.Add({ Pin, Linked, true });
					}
					if (bFirstRow)
					{
						bFirstRow = false;
						PlaceBoundEvents();
					}
				}
			}
			PlaceBoundEvents();
			return Bottom;
		}

		// Furthest column reachable through exec wires from Node among nodes not placed yet
		int32 GetReachMaxLayer(UEdGraphNode* Node, TSet<UEdGraphNode*>& Visited) const
		{
			int32 MaxLayer = Info[Node].Layer;
			Visited.Add(Node);
			ForEachLinked(Node, EGPD_Output, true, [&](UEdGraphPin*, UEdGraphPin* Linked)
			{
				UEdGraphNode* Next = Linked->GetOwningNode();
				const FNodeInfo* NextInfo = Info.Find(Next);
				if (NextInfo && NextInfo->Layer > Info[Node].Layer && !Placed.Contains(Next) && !Visited.Contains(Next))
				{
					MaxLayer = FMath::Max(MaxLayer, GetReachMaxLayer(Next, Visited));
				}
			});
			for (const TPair<UEdGraphNode*, UEdGraphNode*>& Pair : Anchors)
			{
				if (Pair.Value == Node && !Placed.Contains(Pair.Key) && !Visited.Contains(Pair.Key))
				{
					MaxLayer = FMath::Max(MaxLayer, GetReachMaxLayer(Pair.Key, Visited));
				}
			}
			return MaxLayer;
		}

		int32 GetSkyline(int32 FromLayer, int32 ToLayer, const TArray<TArray<FIntPoint>>& InColumns) const
		{
			int32 Skyline = MIN_int32;
			for (int32 Layer = FMath::Max(FromLayer, 0); Layer <= ToLayer && Layer < InColumns.Num(); ++Layer)
			{
				for (const FIntPoint& Span : InColumns[Layer])
				{
					Skyline = FMath::Max(Skyline, Span.Y);
				}
			}
			return Skyline;
		}

		// Places a row below everything before it, or higher up in free space on the left when it keeps the same shape there
		int32 PlaceRowCompact(UEdGraphNode* Root, int32 BelowY, int32 FromLayer, const UEdGraphPin* InPin, int32 LeftLayer)
		{
			TSet<UEdGraphNode*> Visited;
			const int32 ReachLayer = GetReachMaxLayer(Root, Visited);
			const int32 Estimate = GetSkyline(LeftLayer, ReachLayer, Columns);
			if (Estimate != MIN_int32 && Estimate + RowGapY > BelowY - Grid)
			{
				return PlaceExecTree(Root, BelowY, FromLayer, InPin);
			}

			const TArray<TArray<FIntPoint>> SavedColumns = Columns;
			const TSet<UEdGraphNode*> SavedPlaced = Placed;
			const int32 SavedRoutes = Routes.Num();
			const int32 BaseBottom = PlaceExecTree(Root, BelowY, FromLayer, InPin);
			const int32 BaseY = Info[Root].Y;

			TArray<TPair<UEdGraphNode*, int32>> Shape;
			int32 MaxLayer = Info[Root].Layer;
			int32 MinOffset = 0;
			for (UEdGraphNode* Node : Placed)
			{
				if (!SavedPlaced.Contains(Node))
				{
					const int32 Offset = Info[Node].Y - BaseY;
					Shape.Emplace(Node, Offset);
					MaxLayer = FMath::Max(MaxLayer, Info[Node].Layer);
					MinOffset = FMath::Min(MinOffset, Offset);
				}
			}
			const int32 Skyline = GetSkyline(LeftLayer, MaxLayer, SavedColumns);
			const int32 TuckedY = Skyline == MIN_int32 ? BelowY : Skyline + RowGapY - MinOffset;
			if (TuckedY > BaseY - Grid)
			{
				return BaseBottom;
			}

			const TArray<TArray<FIntPoint>> BaseColumns = Columns;
			const TSet<UEdGraphNode*> BasePlaced = Placed;
			const TArray<FRoute> BaseRoutes(Routes.GetData() + SavedRoutes, Routes.Num() - SavedRoutes);
			Columns = SavedColumns;
			Placed = SavedPlaced;
			Routes.SetNum(SavedRoutes);
			const int32 TuckedBottom = PlaceExecTree(Root, TuckedY, FromLayer, InPin);
			bool bSameShape = Info[Root].Y < BaseY && Placed.Num() == BasePlaced.Num();
			for (const TPair<UEdGraphNode*, int32>& Entry : Shape)
			{
				bSameShape &= Placed.Contains(Entry.Key) && Info[Entry.Key].Y - Info[Root].Y == Entry.Value;
			}
			if (bSameShape)
			{
				return TuckedBottom;
			}
			// Back to the row placed below
			Columns = BaseColumns;
			Placed = BasePlaced;
			Routes.SetNum(SavedRoutes);
			Routes.Append(BaseRoutes);
			for (const TPair<UEdGraphNode*, int32>& Entry : Shape)
			{
				Info[Entry.Key].Y = BaseY + Entry.Value;
			}
			return BaseBottom;
		}

		// Like PlaceInColumn, but also keeps the incoming wire's band free in the columns it crosses
		void PlaceExecNode(UEdGraphNode* Node, int32 Desired, int32 FromLayer, const UEdGraphPin* InPin)
		{
			FNodeInfo& NodeInfo = Info[Node];
			const int32 PinOffset = InPin ? EstimatePinOffset(InPin) : 0;
			int32 Y = Desired;
			for (bool bMoved = true; bMoved;)
			{
				bMoved = false;
				for (const FIntPoint& Span : Columns[NodeInfo.Layer])
				{
					if (Y < Span.Y + GapY && Y + NodeInfo.Size.Y + GapY > Span.X)
					{
						Y = Span.Y + GapY;
						bMoved = true;
					}
				}
				for (int32 Layer = FromLayer + 1; InPin && Layer < NodeInfo.Layer; ++Layer)
				{
					for (const FIntPoint& Span : Columns[Layer])
					{
						const int32 WireY = Y + PinOffset;
						if (WireY - WireHalfHeight < Span.Y + PureGapY && WireY + WireHalfHeight + PureGapY > Span.X)
						{
							Y = Span.Y + PureGapY + WireHalfHeight - PinOffset;
							bMoved = true;
						}
					}
				}
			}
			NodeInfo.Y = Y;
			Columns[NodeInfo.Layer].Add(FIntPoint(Y, Y + NodeInfo.Size.Y));
		}

		bool IsBandFree(int32 FromLayer, int32 ToLayer, int32 WireY) const
		{
			for (int32 Layer = FromLayer + 1; Layer < ToLayer; ++Layer)
			{
				for (const FIntPoint& Span : Columns[Layer])
				{
					if (WireY - WireHalfHeight < Span.Y && WireY + WireHalfHeight > Span.X)
					{
						return false;
					}
				}
			}
			return true;
		}

		UK2Node_Knot* SpawnKnot(UEdGraph* Graph, int32 X, int32 Y)
		{
			UK2Node_Knot* Knot = NewObject<UK2Node_Knot>(Graph, NAME_None, RF_Transactional);
			Knot->CreateNewGuid();
			Knot->AllocateDefaultPins();
			Knot->PostPlacedNewNode();
			const FIntPoint Offset = GetKnotPinOffset();
			Knot->NodePosX = Snap(X - Offset.X);
			Knot->NodePosY = Y - Offset.Y;
			Graph->AddNode(Knot, false, false);
			SpawnedKnots.Add(Knot);
			return Knot;
		}

		// Reroute knots in the gutters beside the ends of a wire, so the wire runs along a row or lane instead of across other rows
		void AddRouteKnots(const TArray<int32>& LayerX, int32 OffsetY)
		{
			const UEdGraphSchema_K2* Schema = GetDefault<UEdGraphSchema_K2>();
			for (const FRoute& Route : Routes)
			{
				UEdGraphNode* Source = Route.From->GetOwningNode();
				UEdGraphNode* Target = Route.To->GetOwningNode();
				UEdGraph* Graph = Source->GetGraph();
				if (!Graph || !Route.From->LinkedTo.Contains(Route.To))
				{
					continue;
				}
				const int32 AfterSource = LayerX[Info[Source].Layer + 1] - GapX / 2;
				const int32 BeforeTarget = LayerX[Info[Target].Layer] - GapX / 2;
				TArray<FIntPoint> Points;
				if (Route.LaneY != MIN_int32)
				{
					Points = { FIntPoint(AfterSource, Route.LaneY + OffsetY), FIntPoint(BeforeTarget, Route.LaneY + OffsetY) };
				}
				else if (Route.bNearSource)
				{
					Points = { FIntPoint(AfterSource, Target->NodePosY + EstimatePinOffset(Route.To)) };
				}
				else
				{
					Points = { FIntPoint(BeforeTarget, Source->NodePosY + EstimatePinOffset(Route.From)) };
				}
				Route.From->BreakLinkTo(Route.To);
				UEdGraphPin* Tail = Route.From;
				for (const FIntPoint& Point : Points)
				{
					UK2Node_Knot* Knot = SpawnKnot(Graph, Point.X, Point.Y);
					Schema->TryCreateConnection(Tail, Knot->GetInputPin());
					Tail = Knot->GetOutputPin();
				}
				Schema->TryCreateConnection(Tail, Route.To);
			}
			Routes.Reset();
		}

		// An entry event that joins nodes already placed goes beside the others leading there
		int32 JoinedEntryY(UEdGraphNode* Node) const
		{
			int32 Best = MAX_int32;
			ForEachLinked(Node, EGPD_Output, true, [&](UEdGraphPin*, UEdGraphPin* Linked)
			{
				ForEachLinked(Linked->GetOwningNode(), EGPD_Input, true, [&](UEdGraphPin*, UEdGraphPin* Sibling)
				{
					const UEdGraphNode* Source = Sibling->GetOwningNode();
					if (Source != Node && Placed.Contains(Source))
					{
						Best = FMath::Min(Best, Info[Source].Y);
					}
				});
			});
			return Best;
		}

		int32 LayoutCluster(const TArray<UEdGraphNode*>& Cluster, int32 StartY)
		{
			TArray<UEdGraphNode*> ExecNodes = Cluster.FilterByPredicate([this](const UEdGraphNode* Node) { return Info[Node].bExec; });
			TArray<UEdGraphNode*> PureNodes = Cluster.FilterByPredicate([this](const UEdGraphNode* Node) { return !Info[Node].bExec; });
			AssignExecLayers(ExecNodes);
			for (UEdGraphNode* Node : PureNodes)
			{
				TSet<UEdGraphNode*> Visiting;
				GetPureLayer(Node, Visiting);
			}

			int32 MinLayer = MAX_int32;
			int32 MaxLayer = MIN_int32;
			for (UEdGraphNode* Node : Cluster)
			{
				MinLayer = FMath::Min(MinLayer, Info[Node].Layer);
				MaxLayer = FMath::Max(MaxLayer, Info[Node].Layer);
			}
			const int32 NumLayers = MaxLayer - MinLayer + 1;
			TArray<int32> LayerX;
			LayerX.SetNumZeroed(NumLayers + 1);
			TArray<TArray<UEdGraphNode*>> Layers;
			Layers.SetNum(NumLayers);
			for (UEdGraphNode* Node : Cluster)
			{
				FNodeInfo& NodeInfo = Info[Node];
				NodeInfo.Layer -= MinLayer;
				Layers[NodeInfo.Layer].Add(Node);
				LayerX[NodeInfo.Layer + 1] = FMath::Max(LayerX[NodeInfo.Layer + 1], NodeInfo.Size.X + GapX);
			}
			for (int32 Layer = 1; Layer <= NumLayers; ++Layer)
			{
				LayerX[Layer] += LayerX[Layer - 1];
			}

			// Each entry starts a new row block below the previous one; entries joining placed nodes go beside them
			Columns.Reset();
			Columns.SetNum(NumLayers);
			int32 ClusterBottom = MIN_int32;
			TArray<UEdGraphNode*> Entries = ExecNodes.FilterByPredicate([this](const UEdGraphNode* Node) { return !Anchors.Contains(Node) && !HasExecInput(Node); });
			Entries.StableSort([this](const UEdGraphNode& A, const UEdGraphNode& B) { return Info[&A].Layer < Info[&B].Layer; });
			// Nodes only reachable through a loop go last
			for (UEdGraphNode* Node : ExecNodes)
			{
				if (!Entries.Contains(Node) && !Anchors.Contains(Node))
				{
					Entries.Add(Node);
				}
			}
			for (UEdGraphNode* Entry : Entries)
			{
				if (Placed.Contains(Entry))
				{
					continue;
				}
				const int32 Joined = JoinedEntryY(Entry);
				int32 EntryBottom;
				if (Joined == MAX_int32 && ClusterBottom != MIN_int32)
				{
					EntryBottom = PlaceRowCompact(Entry, ClusterBottom + RowGapY, Info[Entry].Layer, nullptr, 0);
				}
				else
				{
					EntryBottom = PlaceExecTree(Entry, Joined != MAX_int32 ? Joined : 0, Info[Entry].Layer, nullptr);
				}
				ClusterBottom = FMath::Max(ClusterBottom, EntryBottom);
			}
			for (UEdGraphNode* Node : ExecNodes)
			{
				if (!Placed.Contains(Node))
				{
					ClusterBottom = FMath::Max(ClusterBottom, PlaceExecTree(Node, ClusterBottom + RowGapY, Info[Node].Layer, nullptr));
				}
			}
			// Pure nodes left over feed only other pure nodes placed elsewhere, or nothing
			for (UEdGraphNode* Node : PureNodes)
			{
				if (!Placed.Contains(Node))
				{
					int32 Desired = ClusterBottom == MIN_int32 ? 0 : ClusterBottom + RowGapY;
					ForEachLinked(Node, EGPD_Output, false, [&](UEdGraphPin* Pin, UEdGraphPin* Linked)
					{
						if (Placed.Contains(Linked->GetOwningNode()))
						{
							Desired = Info[Linked->GetOwningNode()].Y + EstimatePinOffset(Linked) - EstimatePinOffset(Pin);
						}
					});
					PlaceInColumn(Node, Desired, Columns[Info[Node].Layer], PureGapY);
					Placed.Add(Node);
					ClusterBottom = FMath::Max(ClusterBottom, PlacePureInputs(Node));
				}
			}

			int32 Top = MAX_int32;
			int32 Bottom = MIN_int32;
			for (UEdGraphNode* Node : Cluster)
			{
				Top = FMath::Min(Top, Info[Node].Y);
				Bottom = FMath::Max(Bottom, Info[Node].Y + Info[Node].Size.Y);
			}
			for (UEdGraphNode* Node : Cluster)
			{
				const FNodeInfo& NodeInfo = Info[Node];
				// Right-align nodes narrower than their column, so the gap to the next column stays even for pure inputs
				const int32 ColumnWidth = LayerX[NodeInfo.Layer + 1] - LayerX[NodeInfo.Layer] - GapX;
				const int32 Indent = NodeInfo.bExec ? 0 : ColumnWidth - NodeInfo.Size.X;
				Node->NodePosX = Snap(LayerX[NodeInfo.Layer] + Indent);
				Node->NodePosY = Snap(NodeInfo.Y - Top);
			}
			HugConsumers(Cluster, LayerX);
			StartY =FMath::Min(StartY, FitBelowEarlierClusters(Cluster, StartY));
			for (UEdGraphNode* Node : Cluster)
			{
				Node->NodePosY = Snap(Node->NodePosY + StartY);
			}
			const int32 FirstKnot = SpawnedKnots.Num();
			AddRouteKnots(LayerX, StartY - Top);
			TArray<UEdGraphNode*> Laid = Cluster;
			Laid.Append(SpawnedKnots.GetData() + FirstKnot, SpawnedKnots.Num() - FirstKnot);
			Occupied.Append(GetFootprint(Laid));
			return StartY + Bottom - Top;
		}

		// Columns are as wide as their widest node anywhere in the cluster; pure nodes move right to sit a gap from their
		// nearest consumer, as far as the columns they cross are free at their height
		void HugConsumers(const TArray<UEdGraphNode*>& Cluster, const TArray<int32>& LayerX)
		{
			TArray<UEdGraphNode*> Pure = Cluster.FilterByPredicate([this](const UEdGraphNode* Node) { return !Info[Node].bExec; });
			Pure.StableSort([this](const UEdGraphNode& A, const UEdGraphNode& B) { return Info[&A].Layer > Info[&B].Layer; });
			for (UEdGraphNode* Node : Pure)
			{
				const FNodeInfo& NodeInfo = Info[Node];
				int32 ConsumerX = MAX_int32;
				ForEachLinked(Node, EGPD_Output, false, [&](UEdGraphPin*, UEdGraphPin* Linked)
				{
					const UEdGraphNode* Consumer = Linked->GetOwningNode();
					if (Info.Contains(Consumer) && Consumer->NodePosX > Node->NodePosX)
					{
						ConsumerX = FMath::Min(ConsumerX, Consumer->NodePosX);
					}
				});
				if (ConsumerX == MAX_int32)
				{
					continue;
				}
				int32 X = Snap(ConsumerX - GapX - NodeInfo.Size.X);
				const int32 Y0 = NodeInfo.Y - PureGapY;
				const int32 Y1 = NodeInfo.Y + NodeInfo.Size.Y + PureGapY;
				// Stop short of any other node at this height
				for (const UEdGraphNode* Other : Cluster)
				{
					const FNodeInfo& OtherInfo = Info[Other];
					if (Other != Node && Other->NodePosX > Node->NodePosX && OtherInfo.Y < Y1 && OtherInfo.Y + OtherInfo.Size.Y > Y0
						&& Other->NodePosX < X + NodeInfo.Size.X + GapX)
					{
						X = FMath::Min(X, Other->NodePosX - GapX - NodeInfo.Size.X);
					}
				}
				// And of any column with an exec wire reserved at this height
				for (int32 Layer = NodeInfo.Layer + 1; Layer < Columns.Num() && LayerX[Layer] < X + NodeInfo.Size.X + GapX; ++Layer)
				{
					for (const FIntPoint& Span : Columns[Layer])
					{
						const bool bNode = Cluster.ContainsByPredicate([this, Layer, &Span](const UEdGraphNode* Other)
						{
							const FNodeInfo& OtherInfo = Info[Other];
							return OtherInfo.Layer == Layer && OtherInfo.Y == Span.X && OtherInfo.Y + OtherInfo.Size.Y == Span.Y;
						});
						if (!bNode && Span.X < Y1 && Span.Y > Y0)
						{
							X = FMath::Min(X, LayerX[Layer] - GapX - NodeInfo.Size.X);
						}
					}
				}
				if (X > Node->NodePosX)
				{
					Node->NodePosX = Snap(X);
				}
			}
		}

		// Node boxes plus the box around each wire between them, in graph space
		TArray<FIntRect> GetFootprint(const TArray<UEdGraphNode*>& Nodes) const
		{
			TArray<FIntRect> Rects;
			for (const UEdGraphNode* Node : Nodes)
			{
				const FIntPoint Size = EstimateNodeSize(Node);
				Rects.Emplace(Node->NodePosX, Node->NodePosY, Node->NodePosX + Size.X, Node->NodePosY + Size.Y);
				for (const UEdGraphPin* Pin : Node->Pins)
				{
					if (Pin->Direction != EGPD_Output)
					{
						continue;
					}
					const int32 FromX = Node->NodePosX + Size.X;
					const int32 FromY = Node->NodePosY + EstimatePinOffset(Pin);
					for (const UEdGraphPin* Linked : Pin->LinkedTo)
					{
						const UEdGraphNode* Target = Linked->GetOwningNode();
						if (Nodes.Contains(Target))
						{
							const int32 ToY = Target->NodePosY + EstimatePinOffset(Linked);
							Rects.Emplace(FMath::Min(FromX, Target->NodePosX), FMath::Min(FromY, ToY) - WireHalfHeight,
								FMath::Max(FromX, Target->NodePosX), FMath::Max(FromY, ToY) + WireHalfHeight);
						}
					}
				}
			}
			return Rects;
		}

		// Highest offset that keeps the cluster below everything earlier sharing its columns, so a short cluster can sit under the left of a wide one
		int32 FitBelowEarlierClusters(const TArray<UEdGraphNode*>& Cluster, int32 Fallback) const
		{
			if (Occupied.Num() == 0)
			{
				return Fallback;
			}
			int32 Offset = FitTop;
			for (const FIntRect& Rect : GetFootprint(Cluster))
			{
				for (const FIntRect& Other : Occupied)
				{
					if (Rect.Min.X < Other.Max.X + GapX && Rect.Max.X + GapX > Other.Min.X)
					{
						Offset = FMath::Max(Offset, Other.Max.Y + ClusterGapY / 2 - Rect.Min.Y);
					}
				}
			}
			// Only worth it when the cluster really moves up; otherwise keep the usual spacing
			return Offset < Fallback - ClusterGapY ? Offset : Fallback;
		}

		TMap<const UEdGraphNode*, FNodeInfo> Info;
		TArray<UEdGraphNode*> Ordered;
		TMap<UEdGraphNode*, UEdGraphNode*> Anchors;
		TSet<UEdGraphNode*> Placed;
		TArray<TArray<FIntPoint>> Columns;
		TArray<FIntRect> Occupied;
		TArray<UEdGraphNode*> SpawnedKnots;
		int32 FitTop = 0;
		struct FRoute
		{
			UEdGraphPin* From;
			UEdGraphPin* To;
			bool bNearSource;
			int32 LaneY = MIN_int32;
		};
		TArray<FRoute> Routes;
	};
}

FIntPoint EstimateNodeSize(const UEdGraphNode* Node)
{
	int32 Inputs = 0;
	int32 Outputs = 0;
	int32 WidestInput = 0;
	int32 WidestOutput = 0;
	for (const UEdGraphPin* Pin : Node->Pins)
	{
		if (Pin->bHidden)
		{
			continue;
		}
		const int32 Label = Pin->PinFriendlyName.IsEmpty() && IsExecPin(Pin) && (Pin->PinName == UEdGraphSchema_K2::PN_Execute || Pin->PinName == UEdGraphSchema_K2::PN_Then)
			? 0 : Pin->GetDisplayName().ToString().Len() * CharWidth;
		int32 TagWidth = 0;
		int32 TagRows = 0;
		const bool bTag = GetTagDefault(Pin, TagWidth, TagRows);
		const int32 Width = bTag ? FMath::Max(Label, TagWidth) + 36 : Label + 36 + DefaultValueWidth(Pin);
		if (Pin->Direction == EGPD_Input)
		{
			Inputs += 1 + (bTag ? TagRows : 0);
			WidestInput = FMath::Max(WidestInput, Width);
		}
		else
		{
			++Outputs;
			WidestOutput = FMath::Max(WidestOutput, Width);
		}
	}
	const int32 Rows = FMath::Max(Inputs, Outputs);

	if (IsVariablePill(Node))
	{
		const FString Title = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
		return FIntPoint(FMath::Max(112, Title.Len() * CharWidth + 72), 40);
	}
	if (IsCompact(Node))
	{
		const FString Title = CastChecked<UK2Node>(Node)->GetCompactNodeTitle().ToString();
		const int32 Width = FMath::Max(96, Title.Len() * CompactCharWidth + 48) + WidestInput / 2 + WidestOutput / 2;
		return FIntPoint(Width, FMath::Max(48, PinTop * 2 + Rows * PinRowHeight));
	}

	// Titles can carry a second line ("Target is ...") in a smaller font
	const FString FullTitle = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
	FString Title = FullTitle;
	FString Subtitle;
	FullTitle.Split(TEXT("\n"), &Title, &Subtitle);
	const int32 HeaderWidth = FMath::Max(Title.Len() * TitleCharWidth, Subtitle.Len() * CharWidth) + 72;
	const int32 Header = TitleHeight + (Subtitle.IsEmpty() ? 0 : SubtitleHeight);
	const int32 Width = FMath::Max3(144, HeaderWidth, WidestInput + WidestOutput + 40);
	const int32 Height = Header + PinTop * 2 + PinRowHeight * Rows;
	return FIntPoint(Width, Height);
}

FIntPoint GetKnotPinOffset()
{
	return FIntPoint(16, 8);
}

int32 EstimatePinOffset(const UEdGraphPin* Pin)
{
	const UEdGraphNode* Node = Pin->GetOwningNode();
	if (IsVariablePill(Node))
	{
		return 20;
	}
	int32 Row = 0;
	for (const UEdGraphPin* Other : Node->Pins)
	{
		if (Other == Pin)
		{
			break;
		}
		if (!Other->bHidden && Other->Direction == Pin->Direction)
		{
			++Row;
		}
	}
	int32 Header = 0;
	if (!IsCompact(Node))
	{
		const FString Title = Node->GetNodeTitle(ENodeTitleType::FullTitle).ToString();
		Header = TitleHeight + (Title.Contains(TEXT("\n")) ? SubtitleHeight : 0);
	}
	return Header + PinTop + (Row + GetExtraRowsBefore(Pin)) * PinRowHeight + PinRowHeight / 2;
}

void LayoutGraphNodes(const TArray<UEdGraphNode*>& Roots, const TArray<UEdGraphNode*>& Nodes)
{
	int32 Y = 0;
	const UEdGraph* Graph = Roots.Num() > 0 ? Roots[0]->GetGraph() : (Nodes.Num() > 0 ? Nodes[0]->GetGraph() : nullptr);
	TArray<UEdGraphNode*> AllNodes = Nodes;
	if (Graph)
	{
		// Nodes that were in the graph before the rebuild and are now linked into it (return nodes, kept parent calls) are laid out too
		for (UEdGraphNode* Existing : Graph->Nodes)
		{
			const bool bLinked = Existing->Pins.ContainsByPredicate([](const UEdGraphPin* Pin) { return Pin->LinkedTo.Num() > 0; });
			if (bLinked && !Roots.Contains(Existing) && !AllNodes.Contains(Existing))
			{
				AllNodes.Add(Existing);
			}
		}
		// Start below the rest, such as disabled default events
		bool bAnyExisting = false;
		for (const UEdGraphNode* Existing : Graph->Nodes)
		{
			if (!Roots.Contains(Existing) && !AllNodes.Contains(Existing))
			{
				const int32 ExistingBottom = Existing->NodePosY + EstimateNodeSize(Existing).Y;
				Y = bAnyExisting ? FMath::Max(Y, ExistingBottom) : ExistingBottom;
				bAnyExisting = true;
			}
		}
		Y = bAnyExisting ? Snap(Y + ClusterGapY) : 0;
	}
	FLayout(Roots, AllNodes).Run(Y);
}
}
