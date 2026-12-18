// Folds compiler node expansions in rebuilt graphs back into the editor nodes that produce them

#pragma once

#include "CoreMinimal.h"

class UEdGraph;
class UEdGraphNode;

namespace UE::Meatload
{
	// Replaces spawn, create widget, add component, format text and enum helper calls with their nodes; returns the fold count
	int32 FoldExpandedNodes(UEdGraph* Graph, TArray<UEdGraphNode*>& Nodes, TArray<FString>& OutWarnings);
}
