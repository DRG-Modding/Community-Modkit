#pragma once

#include "CoreMinimal.h"

class UBlueprint;
class UBlueprintGeneratedClass;

namespace UE::Meatload
{
	struct FReconstructOptions
	{
		/**
		 * Variable names to skip when recreating member variables, for properties that some other system already generates
		 */
		TSet<FName> SkipVariableNames;

		bool bReconstructComponentTree = true;

		bool bRebuildGraphs = true;
	};

	/**
	 * Fill the function and event stubs of a copy with nodes rebuilt from the source bytecode
	 */
	void RebuildGraphsOfCopy(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP);

	/**
	 * Copy property values from one object to another across packages, preserving references
	 */
	MEATLOAD_API void CopyObjectValues(UObject* Source, UObject* Dest);

	/**
	 * Reconstruct interfaces, the component tree, member variables and function/event stubs from SourceClass onto NewBP
	 */
	MEATLOAD_API void ReconstructStructure(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP, const FReconstructOptions& Options = FReconstructOptions());

	/**
	 * Compile NewBP and then copy SourceClass's CDO default values onto the freshly compiled CDO
	 */
	MEATLOAD_API void CompileAndCopyDefaults(UBlueprintGeneratedClass* SourceClass, UBlueprint* NewBP);
}
