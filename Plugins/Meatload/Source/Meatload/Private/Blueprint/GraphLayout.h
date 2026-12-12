// Layered layout of rebuilt graphs; execution runs left to right and pure inputs sit in the column before their consumer

#pragma once

#include "CoreMinimal.h"

class UEdGraphNode;
class UEdGraphPin;

namespace UE::Meatload
{
	// Connected nodes are laid out together, each group below the previous one, in the order of Roots
	void LayoutGraphNodes(const TArray<UEdGraphNode*>& Roots, const TArray<UEdGraphNode*>& Nodes);

	// Estimated size; slate measurement is not available in commandlets
	FIntPoint EstimateNodeSize(const UEdGraphNode* Node);

	// Estimated distance from the top of a pin's node to the pin's centre
	int32 EstimatePinOffset(const UEdGraphPin* Pin);

	// Where a reroute knot's wire attaches, relative to the knot's position
	FIntPoint GetKnotPinOffset();
}
