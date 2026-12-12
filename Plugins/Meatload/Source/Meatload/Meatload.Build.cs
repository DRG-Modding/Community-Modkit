using UnrealBuildTool;

public class Meatload : ModuleRules
{
	public Meatload(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		bUseUnity = false;
		CppStandard = CppStandardVersion.Cpp17;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"Json",
			});

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"AssetRegistry",
				"AssetTools",
				"BlueprintGraph",
				"ContentBrowser",
				"RenderCore",
				"Kismet",
				"Projects",
				"Slate",
				"SlateCore",
				"ToolMenus",
				"UMG",
				"UMGEditor",
				"UnrealEd",
			});

		if (Target.Version.MajorVersion >= 5)
		{
			// Mesh and animation copy actions (Private/Visual) use the UE5 DynamicMesh / data model APIs
			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"GeometryCore",
					"MeshConversion",
					"MeshConversionEngineTypes",
					"MeshDescription",
					"SkeletalMeshDescription",
					"StaticMeshDescription",
				});
		}
		else
		{
			PrivateDependencyModuleNames.Add("EditorStyle");
		}
	}
}
