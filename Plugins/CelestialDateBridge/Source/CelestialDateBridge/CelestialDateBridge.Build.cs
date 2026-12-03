using UnrealBuildTool;

public class CelestialDateBridge : ModuleRules
{
	public CelestialDateBridge(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new[]
		{
			"Core",
			"CoreUObject",
			"Engine",
			"CelestialVault"
		});
		PrivateDependencyModuleNames.AddRange(new[] { "GeoReferencing", "RenderCore", "RHI", "CinematicCamera", "Slate", "SlateCore", "InputCore", "UMG", "Json", "HTTP", "ApplicationCore", "EnhancedInput", "ImageWrapper", "ImageCore", "ProceduralMeshComponent", "Chaos", "PhysicsCore", "Niagara", "LECGTruck", "ChaosVehicles", "AnimationCore", "Sockets", "Networking", "WebBrowser" });
		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PublicSystemLibraries.AddRange(new[] { "setupapi.lib", "hid.lib", "comdlg32.lib" });   // DualSense HID reader, import file picker
			PublicSystemLibraries.AddRange(new[] { "bcrypt.lib", "crypt32.lib" });                 // Autodesk sign-in: PKCE SHA-256 + random, DPAPI session
		}
	}
}
