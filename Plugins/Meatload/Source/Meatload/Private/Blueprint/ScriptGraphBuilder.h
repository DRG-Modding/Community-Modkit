// Rebuilds K2 graph bodies from cooked blueprint bytecode

#pragma once

#include "CoreMinimal.h"

class UBlueprint;
class UBlueprintGeneratedClass;

namespace UE::Meatload
{
	struct FRebuildResult
	{
		int32 Graphs = 0;
		int32 Nodes = 0;
		int32 Macros = 0;
		TArray<FString> Warnings;
	};

	struct FRebuildOptions
	{
		bool bResolveMacros = true;
		bool bLayout = true;
	};

	// Fills the event and function stubs of NewBP, made by the uncooked copy, with nodes decoded from SourceClass's bytecode
	FRebuildResult RebuildGraphs(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP, const FRebuildOptions& Options = FRebuildOptions());

	// Marks the struct parameters of cooked functions found by earlier rebuilds, whose metadata the cook dropped
	void ApplyStoredCustomStructureParams();

	// Result of the most recent rebuild run through the engine copy hook
	const FRebuildResult& GetLastRebuildResult();
}
