using UnrealBuildTool;
using System.Collections.Generic;

public class FSDTarget : TargetRules
{
	public FSDTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Game;
		DefaultBuildSettings = BuildSettingsVersion.V2;
		ExtraModuleNames.Add("FSD");
	}
}
