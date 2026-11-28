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
struct FWorldContext;

UCLASS()
class VRLOADINGSCREEN_API UVRLoadingScreenSubsystem : public UGameInstanceSubsystem
{
	GENERATED_BODY()

public:
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;

	UFUNCTION(BlueprintPure, Category = "VR Loading Screen")
	bool IsLoading() const { return bIsLoading; }

	/**
	 * RECOMMENDED way to change levels in VR. Shows the VR loading layer, fades the world out and keeps
	 * rendering for PreTravelDelay seconds so the VR compositor actually receives the layer, and only
	 * then starts the (blocking) level load. On flat screen / no HMD it just opens the level.
	 */
	UFUNCTION(BlueprintCallable, Category = "VR Loading Screen")
	void OpenLevelWithLoadingScreen(FName LevelName, bool bAbsolute = true, FString Options = TEXT(""));

private:
	// ---- Engine callbacks ----
	void HandlePreLoadMap(const FWorldContext& WorldContext, const FString& MapName);
	void HandlePostLoadMap(UWorld* LoadedWorld);
	void HandlePrepareLoadingScreen();
	void HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString);

	// ---- Flat screen (movie player) ----
	TSharedRef<SWidget> BuildFlatWidget() const;

	// ---- VR ----
	bool IsHMDActive() const;
	void ShowVRLoadingScreen();
	void HideVRLoadingScreen();
	void ScheduleHide();
	void CancelScheduledHide();

	bool TryShowXRSplash();
	bool BuildSplashTexture();
	void ShowVRLayer();
	void HideVRLayer();

	/** Renders the loading widget into VRRenderTarget. Optionally reads the pixels back. */
	bool RenderLoadingWidget(TArray<FColor>* OutPixels = nullptr);

	bool bIsLoading = false;
	double ShowTimeSeconds = 0.0;

	FDelegateHandle PreLoadHandle;
	FDelegateHandle PostLoadHandle;
	FDelegateHandle PrepareHandle;
	FDelegateHandle TravelFailureHandle;
	FTSTicker::FDelegateHandle HideTickerHandle;
	FTSTicker::FDelegateHandle TravelTickerHandle;

	UPROPERTY(Transient)
	TObjectPtr<UTextureRenderTarget2D> VRRenderTarget;

	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> VRSplashTexture;

	uint32 VRLayerId = 0;
	bool bVRLayerActive = false;
	bool bXRSplashActive = false;
};