// Create uncooked, editable sibling copies of cooked blueprint and anim blueprint classes

#pragma once

#include "CoreMinimal.h"

class UAnimBlueprintGeneratedClass;
class UBlueprint;
class UBlueprintGeneratedClass;
class UPackage;

namespace UE::Meatload
{
	/**
	 * Create a new blueprint named Name in Package with the same parent class as the cooked SourceClass, then reconstruct its structure and defaults
	 * Returns null and fills OutError on failure. The package is not saved
	 */
	MEATLOAD_API UBlueprint* CreateBlueprintCopy(UBlueprintGeneratedClass* SourceClass, UPackage* Package, FName Name, FText& OutError);

	/**
	 * Same as CreateBlueprintCopy for anim blueprints, also copying the target skeleton
	 * A source with no target skeleton is copied as a template anim blueprint
	 */
	MEATLOAD_API UBlueprint* CreateAnimBlueprintCopy(UAnimBlueprintGeneratedClass* SourceClass, UPackage* Package, FName Name, FText& OutError);
}
