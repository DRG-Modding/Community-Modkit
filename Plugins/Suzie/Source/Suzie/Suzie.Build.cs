using UnrealBuildTool;
public class Suzie : ModuleRules
{
	public Suzie(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		OptimizeCode = CodeOptimization.Never;
		// structured bindings in SuziePlugin.cpp, UE4 defaults to C++14
		CppStandard = CppStandardVersion.Cpp17;

		PublicIncludePaths.AddRange(new string[] {}); 
		
		PrivateIncludePaths.AddRange(new string[] {});


		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
			}
			);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"CoreUObject",
				"Engine",
				"Blutility",
				"Json",
				"UnrealEd",
				"Projects",
				"BlueprintGraph",
				"zlib",
			}
			);

		DynamicallyLoadedModuleNames.AddRange(new string[] {});
	}
}
