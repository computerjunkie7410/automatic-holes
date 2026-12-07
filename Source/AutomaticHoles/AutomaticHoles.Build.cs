using UnrealBuildTool;

public class AutomaticHoles : ModuleRules
{
    public AutomaticHoles(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.NoPCHs;
        CppStandard = CppStandardVersion.Cpp20;
        PrivateDependencyModuleNames.AddRange(new[] { "Core", "CoreUObject", "Engine", "InputCore", "FactoryGame", "SML", "AbstractInstance" });
    }
}
