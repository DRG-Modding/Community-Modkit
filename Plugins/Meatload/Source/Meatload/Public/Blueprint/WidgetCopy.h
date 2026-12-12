// Create uncooked, editable sibling copies of cooked widget blueprint classes

#pragma once

#include "CoreMinimal.h"

class UBlueprint;
class UPackage;
class UWidgetBlueprintGeneratedClass;

namespace UE::Meatload
{
	/**
	 * Create a new widget blueprint named Name in Package with the same parent class as the cooked SourceClass, with a copy of its widget tree,
	 * animations, structure and defaults. Returns null and fills OutError on failure. The package is not saved
	 */
	MEATLOAD_API UBlueprint* CreateWidgetBlueprintCopy(UWidgetBlueprintGeneratedClass* SourceClass, UPackage* Package, FName Name, FText& OutError);
}
