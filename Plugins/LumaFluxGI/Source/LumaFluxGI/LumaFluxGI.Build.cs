using UnrealBuildTool;
public class LumaFluxGI : ModuleRules {
 public LumaFluxGI(ReadOnlyTargetRules Target) : base(Target) {
  PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
  PrivateDependencyModuleNames.AddRange(new [] {"Core","CoreUObject","Engine","Projects","RenderCore","Renderer","RHI"});
 }
}
