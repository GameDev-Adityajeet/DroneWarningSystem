#pragma once

#include "CoreMinimal.h"
#include "Subsystems/GameInstanceSubsystem.h"
#include "Containers/Ticker.h"
#include "Engine/EngineBaseTypes.h"
#include "Widgets/SWidget.h"
#include "VRLoadingScreenSubsystem.generated.h"

class UTextureRenderTarget2D;
class UTexture2D;
class UWorld;
class UPackage;
class FWidgetRenderer;
struct FWorldContext;

/** Phases of an intercepted (deferred) level travel in VR. */
enum class EVRTravelPhase : uint8
{
	Idle,
	/** Travel is on hold, world is fading to black. Frames are still rendering. */
	FadingOut,
	/** Loading layer is visible, destination map is loading asynchronously. Frames are still rendering. */
	Preloading,
	/** Last widget state is rendered for a few frames before the blocking engine load starts. */
	Finalizing,
	/** Travel was handed back to the engine (blocking LoadMap is about to run / running). */
	Releasing
};

UCLASS()
class VRLOADINGSCREEN_API UVRLoadingScreenSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	UFUNCTION(BlueprintPure, Category = "VR Loading Screen")
	bool IsLoading() const { return bIsLoading || TravelPhase != EVRTravelPhase::Idle; }

	/**
	 * Optional. Normal Open Level nodes are intercepted automatically in VR (see Settings -> bInterceptTravel).
	 * This node always goes through the VR loading flow, even if interception is disabled in the settings.
	 * On flat screen / no HMD it just opens the level.
	 */
	UFUNCTION(BlueprintCallable, Category = "VR Loading Screen")
	void OpenLevelWithLoadingScreen(FName LevelName, bool bAbsolute = true, FString Options = TEXT(""));

	/** Shows the VR loading screen for Seconds without changing level. Useful to check that the layer is visible on a headset. */
	UFUNCTION(BlueprintCallable, Category = "VR Loading Screen")
	void PreviewLoadingScreen(float Seconds = 5.f);

private:
	// ---- Engine callbacks ----
	void HandlePreLoadMap(const FWorldContext& WorldContext, const FString& MapName);
	void HandlePostLoadMap(UWorld* LoadedWorld);
	void HandlePrepareLoadingScreen();
	void HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString);
	void HandleWorldPostActorTick(UWorld* World, ELevelTick TickType, float DeltaSeconds);

	// ---- Flat screen (movie player) ----
	TSharedRef<SWidget> BuildLoadingWidget(bool bForVR) const;

	// ---- Deferred travel (VR) ----
	void BeginDeferredTravel(UWorld* World, FWorldContext& Context);
	bool TickDeferredTravel(float DeltaTime);
	void ReleaseDeferredTravel(UWorld* World);
	void AbortDeferredTravel(bool bFromTicker);
	void StopTravelTicker();

	void BeginMapPreload(UWorld* World);
	void HandlePreloadComplete(const FName& PackageName, UPackage* LoadedPackage, int32 ResultAsInt);
	void ClearPreloadReferences();
	void RefreshProgressWidget(double Now, bool bForce);

	// ---- VR ----
	bool IsHMDActive() const;
	void LogXRState(const TCHAR* Where) const;
	FVector2D GetQuadSizeCm() const;

	/** bBlockingPhase = true when called from PreLoadMap, i.e. the game thread is about to block. */
	void ShowVRLoadingScreen(bool bBlockingPhase);
	void HideVRLoadingScreen();
	void FinishAndHide();
	void ScheduleHide();
	void CancelScheduledHide();

	bool TryShowXRSplash();
	bool BuildSplashTexture();
	void ShowVRLayer();
	void HideVRLayer();

	/** Renders the loading widget into VRRenderTarget. Optionally reads the pixels back. */
	bool RenderLoadingWidget(TArray<FColor>* OutPixels = nullptr, bool bFlush = true);

	// ---- State ----
	bool bIsLoading = false;
	double ShowTimeSeconds = 0.0;
	float CurrentProgress = -1.f; // 0..1, negative = unknown

	FDelegateHandle PreLoadHandle;
	FDelegateHandle PostLoadHandle;
	FDelegateHandle PrepareHandle;
	FDelegateHandle TravelFailureHandle;
	FDelegateHandle PostActorTickHandle;
	FTSTicker::FDelegateHandle HideTickerHandle;
	FTSTicker::FDelegateHandle TravelTickerHandle;
	FTSTicker::FDelegateHandle DebugTickerHandle;

	// ---- Deferred travel state ----
	EVRTravelPhase TravelPhase = EVRTravelPhase::Idle;
	FString DeferredURL;
	uint8 DeferredTravelType = 0;
	TWeakObjectPtr<UWorld> DeferredWorld;
	double DeferStartSeconds = 0.0;
	double PreloadStartSeconds = 0.0;
	double FinalizeStartSeconds = 0.0;
	double LastWidgetRefreshSeconds = 0.0;
	bool bTravelReleased = false;     // the travel currently in flight is the one WE released, do not intercept it again
	bool bForceInterceptNext = false; // set by OpenLevelWithLoadingScreen
	bool bWorldFadedOut = false;      // we faded the old world out and owe the new world a fade-in

	FName PreloadPackageName;
	int32 PreloadRequestId = INDEX_NONE;
	bool bPreloadFinished = true;
	bool bPreloadSucceeded = false;

	/** Keep the preloaded map alive until the engine has picked it up. */
	UPROPERTY(Transient)
	TObjectPtr<UPackage> PreloadedPackage;

	UPROPERTY(Transient)
	TObjectPtr<UWorld> PreloadedWorld;

	TSharedPtr<FWidgetRenderer> WidgetRenderer;

	UPROPERTY(Transient)
	TObjectPtr<UTextureRenderTarget2D> VRRenderTarget;

	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> VRSplashTexture;

	uint32 VRLayerId = 0;
	bool bVRLayerActive = false;
	bool bXRSplashActive = false;
};	