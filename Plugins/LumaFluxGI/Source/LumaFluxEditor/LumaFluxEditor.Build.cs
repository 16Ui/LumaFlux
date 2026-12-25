using UnrealBuildTool;

public class LumaFluxEditor : ModuleRules
{
    public LumaFluxEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Core", "CoreUObject", "InputCore", "Slate", "SlateCore",
            "MainFrame", "WorkspaceMenuStructure", "UnrealEd", "Engine"
        });
    }
}
