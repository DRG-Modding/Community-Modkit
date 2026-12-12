using UnrealBuildTool;
using System.Collections.Generic;

public class FSDEditorTarget : TargetRules
{
	public FSDEditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.V2;
		ExtraModuleNames.Add("FSD");
	}
}
