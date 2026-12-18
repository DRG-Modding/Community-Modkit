// Finds expanded macro bodies in rebuilt graphs and folds them back into macro instance nodes

#pragma once

#include "CoreMinimal.h"

class UEdGraph;
class UEdGraphNode;

namespace UE::Meatload
{
	// Node kind and member it refers to, used to compare rebuilt nodes with macro patterns
	FString GetNodeSignature(const UEdGraphNode* Node);

	// Replaces exact macro expansions among Nodes with macro instances. Nodes is updated to the graph's new node set
	int32 ResolveMacros(UEdGraph* Graph, TArray<UEdGraphNode*>& Nodes, TArray<FString>& OutWarnings);

	// Number of macro patterns available, building them on first use
	int32 GetMacroPatternCount();
}
