#pragma once

#include "CoreMinimal.h"
#include "Engine/DeveloperSettings.h"
#include "VRLoadingScreenSettings.generated.h"

UENUM()
enum class EVRLoadingPresentation : uint8
{
	/** Use the XR runtime's native loading screen if it has one, otherwise a stereo layer. */
	Auto,
	/** Always use an IStereoLayers quad layer (works on OpenXR / SteamVR / Link). */
	StereoLayerOnly,
	/** Only use the runtime's IXRLoadingScreen (e.g. Oculus splash). Shows nothing if unsupported. */
	XRSplashOnly
};

UCLASS(Config = Game, DefaultConfig, meta = (DisplayName = "VR Loading Screen"))
class VRLOADINGSCREEN_API UVRLoadingScreenSettings : public UDeveloperSettings
{
	GENERATED_BODY()

public:
	UVRLoadingScreenSettings() { CategoryName = TEXT("Plugins"); }

	UPROPERTY(Config, EditAnywhere, Category = "General")
	bool bEnabled = true;

	/** Minimum time the loading screen stays up (flat and VR). */
	UPROPERTY(Config, EditAnywhere, Category = "General", meta = (ClampMin = "0.0"))
	float MinDisplayTime = 1.5f;

	UPROPERTY(Config, EditAnywhere, Category = "Flat Screen")
	FString LoadingText = TEXT("Loading...");

	UPROPERTY(Config, EditAnywhere, Category = "Flat Screen")
	FLinearColor BackgroundColor = FLinearColor::Black;

	UPROPERTY(Config, EditAnywhere, Category = "VR")
	EVRLoadingPresentation VRPresentation = EVRLoadingPresentation::Auto;

	/** Distance of the head-locked quad from the eyes, in cm. */
	UPROPERTY(Config, EditAnywhere, Category = "VR", meta = (ClampMin = "50.0"))
	float VRDistanceCm = 300.f;

	/** Width of the quad in cm (height is derived at 16:9). */
	UPROPERTY(Config, EditAnywhere, Category = "VR", meta = (ClampMin = "10.0"))
	float VRQuadWidthCm = 300.f;

	/**
	 * Used by OpenLevelWithLoadingScreen: seconds to keep rendering frames (world fading to black,
	 * loading layer visible) BEFORE the blocking level load starts. The compositor only receives the
	 * layer in a rendered frame, so this must be > 0 for the layer to be visible during the load.
	 */
	UPROPERTY(Config, EditAnywhere, Category = "VR", meta = (ClampMin = "0.0"))
	float PreTravelDelay = 0.4f;

	static const UVRLoadingScreenSettings* Get() { return GetDefault<UVRLoadingScreenSettings>(); }
};