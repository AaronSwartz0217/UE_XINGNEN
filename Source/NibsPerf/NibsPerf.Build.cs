using UnrealBuildTool;

public class NibsPerf : ModuleRules
{
	public NibsPerf(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"InputCore",
			"UMG",
			"Slate",
			"SlateCore",
			"RHI",
			"RenderCore",
			"ApplicationCore",
			"DeveloperSettings"
		});

		// 不硬依赖 MetaXR / Niagara，运行时按类名或模块可用性做弱引用。
	}
}