#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "VRLoadingScreenSettings.generated.h"

UENUM()
enum class EVRLoadingPresentation : uint8
{
	/**
	 * Recommended. Head-locked stereo layer while frames are still being rendered (fade + async preload),
	 * plus the XR runtime's own loading screen (IXRLoadingScreen, if it has one) for the blocking part of the load.
	 */
	Auto,
	/** Only use an IStereoLayers quad layer (works on OpenXR / SteamVR / Link). */
	StereoLayerOnly,
	/** Only use the runtime's IXRLoadingScreen (e.g. Meta splash). Shows nothing if unsupported. */
	XRSplashOnly
};

UCLASS(Config = Game, DefaultConfig, meta = (DisplayName = "VR Loading Screen"))
class VRLOADINGSCREEN_API UVRLoadingScreenSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UVRLoadingScreenSettings() { CategoryName = TEXT("Plugins"); }

	// ------------------------------------------------------------------------------------
	// General
	// ------------------------------------------------------------------------------------

	UPROPERTY(Config, EditAnywhere, Category = "General")
	bool bEnabled = true;

	/** Minimum time the loading screen stays up (flat and VR). */
	UPROPERTY(Config, EditAnywhere, Category = "General", meta = (ClampMin = "0.0"))
	float MinDisplayTime = 1.5f;

	/**
	 * VR only: extra time the loading layer is kept AFTER the new level finished loading. Hides the first
	 * frames of the new level (shader hitches, tracking re-init) so the player never sees a stutter.
	 */
	UPROPERTY(Config, EditAnywhere, Category = "General", meta = (ClampMin = "0.0"))
	float PostLoadHoldSeconds = 0.5f;

	// ------------------------------------------------------------------------------------
	// Flat screen
	// ------------------------------------------------------------------------------------

	UPROPERTY(Config, EditAnywhere, Category = "Flat Screen")
	FString LoadingText = TEXT("Loading...");

	UPROPERTY(Config, EditAnywhere, Category = "Flat Screen")
	FLinearColor BackgroundColor = FLinearColor::Black;

	// ------------------------------------------------------------------------------------
	// VR presentation
	// ------------------------------------------------------------------------------------

	UPROPERTY(Config, EditAnywhere, Category = "VR")
	EVRLoadingPresentation VRPresentation = EVRLoadingPresentation::Auto;

	/** Distance of the head-locked quad from the eyes, in cm. */
	UPROPERTY(Config, EditAnywhere, Category = "VR", meta = (ClampMin = "50.0"))
	float VRDistanceCm = 300.f;

	/**
	 * Horizontal field of view the quad covers (degrees). The quad is opaque and acts as a full backdrop, so it
	 * must be wider than the headset's FOV (Quest 3 is roughly 110 x 96 degrees). 140 is a safe default.
	 */
	UPROPERTY(Config, EditAnywhere, Category = "VR", meta = (ClampMin = "30.0", ClampMax = "170.0"))
	float VRQuadFOVDegrees = 140.f;

	// ------------------------------------------------------------------------------------
	// VR level travel
	// ------------------------------------------------------------------------------------

	/**
	 * VR only. When something requests a level change (Open Level node, UGameplayStatics::OpenLevel, ClientTravel)
	 * the plugin puts the travel on hold, fades out, shows the loading layer and loads the destination map
	 * ASYNCHRONOUSLY while the game keeps rendering frames. Only then is the travel released.
	 * This is what makes the loading screen reach the headset: a blocking LoadMap renders no frames at all.
	 * NOTE: console "open <map>" and ServerTravel cannot be intercepted.
	 */
	UPROPERTY(Config, EditAnywhere, Category = "VR Travel")
	bool bInterceptTravel = true;

	/** Preload the destination map package asynchronously before the (blocking) engine map load starts. */
	UPROPERTY(Config, EditAnywhere, Category = "VR Travel")
	bool bPreloadDestination = true;

	/** Seconds the world fades to black before the loading layer appears and the preload starts. */
	UPROPERTY(Config, EditAnywhere, Category = "VR Travel", meta = (ClampMin = "0.0"))
	float FadeOutSeconds = 0.25f;

	/** Seconds the new level fades in from black after the loading layer is removed. */
	UPROPERTY(Config, EditAnywhere, Category = "VR Travel", meta = (ClampMin = "0.0"))
	float FadeInSeconds = 0.35f;

	/** Safety net: if the async preload has not finished after this many seconds, the travel is released anyway. */
	UPROPERTY(Config, EditAnywhere, Category = "VR Travel", meta = (ClampMin = "1.0"))
	float PreloadTimeoutSeconds = 45.f;

	// ------------------------------------------------------------------------------------
	// Debug (for testing on a headset without changing levels)
	// ------------------------------------------------------------------------------------

	/**
	 * Shows the VR loading screen ~5 seconds after the app starts, for DebugStartupSeconds, without any level
	 * change. Enable this in the FIRST test build: if the tester cannot see it, the layer itself is the problem
	 * (not the travel logic). Disable it for release builds.
	 */
	UPROPERTY(Config, EditAnywhere, Category = "Debug")
	bool bDebugShowAtStartup = false;

	UPROPERTY(Config, EditAnywhere, Category = "Debug", meta = (ClampMin = "1.0"))
	float DebugStartupSeconds = 6.f;

	static const UVRLoadingScreenSettings* Get() { return GetDefault<UVRLoadingScreenSettings>(); }
};