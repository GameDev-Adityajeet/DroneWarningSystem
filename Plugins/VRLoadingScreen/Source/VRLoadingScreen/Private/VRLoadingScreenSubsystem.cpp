#include "VRLoadingScreenSubsystem.h"
#include "VRLoadingScreen.h"
#include "VRLoadingScreenSettings.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Engine/GameInstance.h"
#include "Engine/Texture2D.h"
#include "Engine/TextureRenderTarget2D.h"
#include "TextureResource.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/Package.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "MoviePlayer.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/SOverlay.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Images/SThrobber.h"
#include "IXRTrackingSystem.h"
#include "IHeadMountedDisplay.h"
#include "StereoRendering.h"
#include "IStereoLayers.h"
#include "IXRLoadingScreen.h"
#include "Slate/WidgetRenderer.h"
#include "RenderingThread.h"
#include "RHI.h"
#include "Kismet/GameplayStatics.h"
#include "GameFramework/PlayerController.h"
#include "Camera/PlayerCameraManager.h"
#include "HAL/PlatformTime.h"

namespace
{
	constexpr int32 SplashWidth = 1920;
	constexpr int32 SplashHeight = 1080;

	/** How often the progress text is re-rendered while the async preload runs. */
	constexpr double WidgetRefreshInterval = 0.125;

	/** Time the final widget state is rendered (several frames) before the blocking engine load starts. */
	constexpr double FinalizeDelaySeconds = 0.15;
}

// ============================================================================================
// Lifecycle
// ============================================================================================

bool UVRLoadingScreenSubsystem::ShouldCreateSubsystem(UObject* Outer) const
{
	const bool bCreate = Super::ShouldCreateSubsystem(Outer)
		&& !IsRunningDedicatedServer()
		&& !IsRunningCommandlet();

	UE_LOG(LogVRLoading, Display, TEXT("ShouldCreateSubsystem -> %s"), bCreate ? TEXT("yes") : TEXT("no"));
	return bCreate;
}

void UVRLoadingScreenSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);

	PreLoadHandle = FCoreUObjectDelegates::PreLoadMapWithContext.AddUObject(
		this, &UVRLoadingScreenSubsystem::HandlePreLoadMap);
	PostLoadHandle = FCoreUObjectDelegates::PostLoadMapWithWorld.AddUObject(
		this, &UVRLoadingScreenSubsystem::HandlePostLoadMap);
	PostActorTickHandle = FWorldDelegates::OnWorldPostActorTick.AddUObject(
		this, &UVRLoadingScreenSubsystem::HandleWorldPostActorTick);

	if (GEngine)
	{
		TravelFailureHandle = GEngine->OnTravelFailure().AddUObject(
			this, &UVRLoadingScreenSubsystem::HandleTravelFailure);
	}

	if (IsMoviePlayerEnabled() && GetMoviePlayer())
	{
		PrepareHandle = GetMoviePlayer()->OnPrepareLoadingScreen().AddUObject(
			this, &UVRLoadingScreenSubsystem::HandlePrepareLoadingScreen);
	}

	UE_LOG(LogVRLoading, Display, TEXT("VR Loading Screen subsystem INITIALIZED (movie player enabled: %s, HMD active now: %s)"),
		IsMoviePlayerEnabled() ? TEXT("yes") : TEXT("no"),
		IsHMDActive() ? TEXT("yes") : TEXT("no"));
	LogXRState(TEXT("Initialize"));

	// Debug helper: show the layer a few seconds after startup, no level change involved.
	if (UVRLoadingScreenSettings::Get()->bDebugShowAtStartup)
	{
		UE_LOG(LogVRLoading, Display, TEXT("Debug: bDebugShowAtStartup is ON, the loading screen will be previewed shortly"));
		const TSharedRef<int32> Attempts = MakeShared<int32>(0);
		DebugTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateWeakLambda(this, [this, Attempts](float) -> bool
			{
				++(*Attempts);
				if (!IsHMDActive() && *Attempts < 6)
				{
					UE_LOG(LogVRLoading, Display, TEXT("Debug: HMD not active yet (attempt %d), retrying"), *Attempts);
					return true; // try again in 5 s
				}
				DebugTickerHandle.Reset();
				PreviewLoadingScreen(UVRLoadingScreenSettings::Get()->DebugStartupSeconds);
				return false;
			}),
			5.f);
	}
}

void UVRLoadingScreenSubsystem::Deinitialize()
{
	FCoreUObjectDelegates::PreLoadMapWithContext.Remove(PreLoadHandle);
	FCoreUObjectDelegates::PostLoadMapWithWorld.Remove(PostLoadHandle);
	FWorldDelegates::OnWorldPostActorTick.Remove(PostActorTickHandle);
	if (GEngine)
	{
		GEngine->OnTravelFailure().Remove(TravelFailureHandle);
	}
	if (PrepareHandle.IsValid() && GetMoviePlayer())
	{
		GetMoviePlayer()->OnPrepareLoadingScreen().Remove(PrepareHandle);
	}

	StopTravelTicker();
	if (DebugTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(DebugTickerHandle);
		DebugTickerHandle.Reset();
	}

	HideVRLoadingScreen();
	ClearPreloadReferences();

	if (WidgetRenderer.IsValid())
	{
		FlushRenderingCommands();
		WidgetRenderer.Reset();
	}

	Super::Deinitialize();
}

// ============================================================================================
// Engine callbacks
// ============================================================================================

void UVRLoadingScreenSubsystem::HandlePreLoadMap(const FWorldContext& WorldContext, const FString& MapName)
{
	UE_LOG(LogVRLoading, Display, TEXT("PreLoadMap: %s (owner match: %s)"), *MapName,
		WorldContext.OwningGameInstance == GetGameInstance() ? TEXT("yes") : TEXT("no"));

	// Ignore loads that belong to other game instances (e.g. editor preview worlds)
	if (WorldContext.OwningGameInstance != GetGameInstance())
	{
		return;
	}

	bIsLoading = true;

	// Some OTHER travel (console "open", ServerTravel, ...) started while we were still holding ours: the engine wins.
	if (TravelPhase != EVRTravelPhase::Idle && TravelPhase != EVRTravelPhase::Releasing)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("A map load started while a deferred travel was pending - dropping the deferred travel"));
		StopTravelTicker();
		TravelPhase = EVRTravelPhase::Idle;
		DeferredURL.Empty();
	}

	const bool bHMD = IsHMDActive();
	LogXRState(TEXT("PreLoadMap"));
	UE_LOG(LogVRLoading, Display, TEXT("HMD active: %s | enabled in settings: %s | travel phase: %d"),
		bHMD ? TEXT("yes") : TEXT("no"),
		UVRLoadingScreenSettings::Get()->bEnabled ? TEXT("yes") : TEXT("no"),
		static_cast<int32>(TravelPhase));

	if (UVRLoadingScreenSettings::Get()->bEnabled && bHMD)
	{
		// Normal case with interception: the layer is already up and frames were rendered for a while, this only
		// adds the XR runtime's own loading screen as an extra safety net for the blocking part.
		// Without interception (console "open"...): best effort, no more frames will be rendered during the load.
		ShowVRLoadingScreen(/*bBlockingPhase=*/true);
	}
}

void UVRLoadingScreenSubsystem::HandlePostLoadMap(UWorld* LoadedWorld)
{
	if (!bIsLoading || !LoadedWorld || LoadedWorld->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	bIsLoading = false;
	bTravelReleased = false;
	TravelPhase = EVRTravelPhase::Idle;
	DeferredURL.Empty();
	ClearPreloadReferences();

	UE_LOG(LogVRLoading, Display, TEXT("Load FINISHED: %s"), *LoadedWorld->GetMapName());

	ScheduleHide();
}

void UVRLoadingScreenSubsystem::HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString)
{
	UE_LOG(LogVRLoading, Warning, TEXT("Travel failed (%s), removing loading screen"), *ErrorString);
	bIsLoading = false;
	AbortDeferredTravel(/*bFromTicker=*/false);
	HideVRLoadingScreen();

	if (World)
	{
		if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
		{
			if (PC->PlayerCameraManager)
			{
				PC->PlayerCameraManager->StartCameraFade(1.f, 0.f, 0.25f, FLinearColor::Black, false, false);
			}
		}
	}
	bWorldFadedOut = false;
}

void UVRLoadingScreenSubsystem::HandlePrepareLoadingScreen()
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	if (!Settings->bEnabled)
	{
		return;
	}
	if (IsHMDActive())
	{
		// The movie player's flat Slate window renders into the HMD as a single flat image
		// (this is what caused the "only one eye" result). VR is handled by the stereo layer instead.
		UE_LOG(LogVRLoading, Display, TEXT("HMD active, skipping flat loading screen (VR layer handles it)"));
		return;
	}

	FLoadingScreenAttributes Attributes;
	Attributes.bAutoCompleteWhenLoadingCompletes = true;
	Attributes.bMoviesAreSkippable = false;
	Attributes.bWaitForManualStop = false;
	Attributes.MinimumLoadingScreenDisplayTime = Settings->MinDisplayTime;
	Attributes.WidgetLoadingScreen = BuildLoadingWidget(/*bForVR=*/false);

	GetMoviePlayer()->SetupLoadingScreen(Attributes);
	UE_LOG(LogVRLoading, Display, TEXT("Flat loading screen prepared"));
}

// ============================================================================================
// Travel interception (VR)
//
// WHY: UEngine::LoadMap blocks the game thread. While it blocks, NO frames are rendered and NO frames are
// submitted to the XR compositor, so a stereo layer created inside PreLoadMap can never reach the headset.
// UGameplayStatics::OpenLevel does not load anything itself: it only writes FWorldContext::TravelURL, and the
// engine starts the real load at the start of the NEXT frame (UEngine::TickWorldTravel). We use that one-frame gap:
// after actors ticked we take the pending URL away, keep the game running (fade, layer, async preload) and
// hand the URL back to the engine when everything is ready.
// ============================================================================================

void UVRLoadingScreenSubsystem::HandleWorldPostActorTick(UWorld* World, ELevelTick TickType, float DeltaSeconds)
{
	if (!World || !GEngine || World->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	FWorldContext* Context = GEngine->GetWorldContextFromWorld(World);
	if (!Context || Context->TravelURL.IsEmpty())
	{
		return;
	}

	if (bTravelReleased)
	{
		return; // this is the travel we released ourselves
	}

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	if (!Settings->bEnabled || !(Settings->bInterceptTravel || bForceInterceptNext) || !IsHMDActive())
	{
		return;
	}

	if (World->WorldType != EWorldType::Game && World->WorldType != EWorldType::PIE)
	{
		return;
	}

	if (TravelPhase != EVRTravelPhase::Idle)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("A travel is already being prepared, ignoring new request: %s"), *Context->TravelURL);
		Context->TravelURL.Empty();
		return;
	}

	bForceInterceptNext = false;
	BeginDeferredTravel(World, *Context);
}

void UVRLoadingScreenSubsystem::BeginDeferredTravel(UWorld* World, FWorldContext& Context)
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();

	DeferredURL = Context.TravelURL;
	DeferredTravelType = Context.TravelType;
	DeferredWorld = World;
	Context.TravelURL.Empty(); // put the engine's travel on hold, we hand it back in ReleaseDeferredTravel()

	DeferStartSeconds = FPlatformTime::Seconds();
	PreloadPackageName = NAME_None;
	bPreloadFinished = false;
	bPreloadSucceeded = false;
	TravelPhase = EVRTravelPhase::FadingOut;

	UE_LOG(LogVRLoading, Display, TEXT("Deferring travel to '%s' (intercepted). Fade %.2fs, then loading layer + async preload."),
		*DeferredURL, Settings->FadeOutSeconds);
	LogXRState(TEXT("BeginDeferredTravel"));

	if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
	{
		if (PC->PlayerCameraManager)
		{
			PC->PlayerCameraManager->StartCameraFade(0.f, 1.f, FMath::Max(Settings->FadeOutSeconds, 0.01f),
				FLinearColor::Black, false, true);
			bWorldFadedOut = true;
		}
	}

	StopTravelTicker();
	TravelTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateWeakLambda(this, [this](float DeltaTime) -> bool
		{
			return TickDeferredTravel(DeltaTime);
		}),
		0.f); // every frame
}

bool UVRLoadingScreenSubsystem::TickDeferredTravel(float DeltaTime)
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	UWorld* World = DeferredWorld.Get();
	if (!World || !GEngine)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("World went away while a travel was deferred, aborting"));
		AbortDeferredTravel(/*bFromTicker=*/true);
		return false;
	}

	const double Now = FPlatformTime::Seconds();

	switch (TravelPhase)
	{
	case EVRTravelPhase::FadingOut:
	{
		if ((Now - DeferStartSeconds) < Settings->FadeOutSeconds)
		{
			return true;
		}

		ShowVRLoadingScreen(/*bBlockingPhase=*/false);

		PreloadStartSeconds = Now;
		LastWidgetRefreshSeconds = Now;
		TravelPhase = EVRTravelPhase::Preloading;
		BeginMapPreload(World);
		return true;
	}

	case EVRTravelPhase::Preloading:
	{
		RefreshProgressWidget(Now, /*bForce=*/false);

		const bool bMinTimeMet = (Now - ShowTimeSeconds) >= Settings->MinDisplayTime;
		const bool bTimedOut = (Now - PreloadStartSeconds) >= Settings->PreloadTimeoutSeconds;
		if (bTimedOut && !bPreloadFinished)
		{
			UE_LOG(LogVRLoading, Warning, TEXT("Preload timed out after %.0fs, releasing travel anyway"), Settings->PreloadTimeoutSeconds);
		}

		if ((bPreloadFinished && bMinTimeMet) || bTimedOut)
		{
			// Render the final state ("100%") for a few frames, then release.
			CurrentProgress = bPreloadSucceeded ? 1.f : -1.f;
			RefreshProgressWidget(Now, /*bForce=*/true);
			FinalizeStartSeconds = Now;
			TravelPhase = EVRTravelPhase::Finalizing;
		}
		return true;
	}

	case EVRTravelPhase::Finalizing:
	{
		if ((Now - FinalizeStartSeconds) < FinalizeDelaySeconds)
		{
			return true;
		}
		ReleaseDeferredTravel(World);
		return false; // one-shot, ticker is removed
	}

	default:
		TravelTickerHandle.Reset();
		return false;
	}
}

void UVRLoadingScreenSubsystem::ReleaseDeferredTravel(UWorld* World)
{
	TravelTickerHandle.Reset(); // the ticker returns false right after this call and is removed by the core ticker
	TravelPhase = EVRTravelPhase::Releasing;
	bTravelReleased = true;

	UE_LOG(LogVRLoading, Display, TEXT("Releasing travel to '%s' (preload %s). The blocking engine load starts now."),
		*DeferredURL, bPreloadSucceeded ? TEXT("succeeded") : TEXT("not used / failed"));

	// The engine starts the real LoadMap at the beginning of the next tick (UEngine::TickWorldTravel).
	GEngine->SetClientTravel(World, *DeferredURL, static_cast<ETravelType>(DeferredTravelType));
}

void UVRLoadingScreenSubsystem::StopTravelTicker()
{
	if (TravelTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TravelTickerHandle);
		TravelTickerHandle.Reset();
	}
}

void UVRLoadingScreenSubsystem::AbortDeferredTravel(bool bFromTicker)
{
	if (bFromTicker)
	{
		TravelTickerHandle.Reset(); // caller returns false, the core ticker removes it
	}
	else
	{
		StopTravelTicker();
	}

	TravelPhase = EVRTravelPhase::Idle;
	bTravelReleased = false;
	bForceInterceptNext = false;
	DeferredURL.Empty();
	ClearPreloadReferences();
}

// ============================================================================================
// Async preload of the destination map
//
// The heavy part of a level change (disk IO, PostLoad of every referenced asset) happens here, on the async loading
// thread, while the game thread keeps ticking and rendering. When the engine finally runs LoadMap, the package is
// already in memory and LoadMap only has to initialize the world.
// ============================================================================================

void UVRLoadingScreenSubsystem::BeginMapPreload(UWorld* World)
{
	// Default: nothing to wait for
	bPreloadFinished = true;
	bPreloadSucceeded = false;

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	if (!Settings->bPreloadDestination)
	{
		UE_LOG(LogVRLoading, Display, TEXT("Preload disabled in settings"));
		return;
	}

	if (World->WorldType != EWorldType::Game)
	{
		UE_LOG(LogVRLoading, Display, TEXT("Preload skipped (not a packaged/standalone game world, e.g. PIE)"));
		return;
	}

	FWorldContext* Context = GEngine->GetWorldContextFromWorld(World);
	if (!Context)
	{
		return;
	}

	const FURL DestinationURL(&Context->LastURL, *DeferredURL, static_cast<ETravelType>(DeferredTravelType));
	if (!DestinationURL.IsLocalInternal())
	{
		UE_LOG(LogVRLoading, Display, TEXT("Preload skipped (destination is not a local map: %s)"), *DeferredURL);
		return;
	}

	FString LongPackageName;
	if (FPackageName::IsValidLongPackageName(DestinationURL.Map, /*bIncludeReadOnlyRoots=*/true))
	{
		LongPackageName = DestinationURL.Map;
	}
	else if (!FPackageName::SearchForPackageOnDisk(DestinationURL.Map, &LongPackageName))
	{
		UE_LOG(LogVRLoading, Warning, TEXT("Preload skipped (could not resolve map '%s' to a package)"), *DestinationURL.Map);
		return;
	}

	PreloadPackageName = FName(*LongPackageName);
	bPreloadFinished = false;

	const FPackagePath PackagePath = FPackagePath::FromPackageNameChecked(PreloadPackageName);
	FLoadPackageAsyncDelegate OnDone = FLoadPackageAsyncDelegate::CreateWeakLambda(this,
		[this](const FName& PackageName, UPackage* LoadedPackage, EAsyncLoadingResult::Type Result)
		{
			HandlePreloadComplete(PackageName, LoadedPackage, static_cast<int32>(Result));
		});

	UE_LOG(LogVRLoading, Display, TEXT("Preload started: %s"), *LongPackageName);
	PreloadRequestId = LoadPackageAsync(PackagePath, NAME_None, OnDone, PKG_None, INDEX_NONE, 0);
}

void UVRLoadingScreenSubsystem::HandlePreloadComplete(const FName& PackageName, UPackage* LoadedPackage, int32 ResultAsInt)
{
	const bool bOk = (ResultAsInt == static_cast<int32>(EAsyncLoadingResult::Succeeded)) && LoadedPackage != nullptr;

	bPreloadFinished = true;
	bPreloadSucceeded = bOk;

	if (bOk)
	{
		// Keep the map alive until the engine's LoadMap has picked it up (cleared in HandlePostLoadMap).
		PreloadedPackage = LoadedPackage;
		PreloadedWorld = UWorld::FindWorldInPackage(LoadedPackage);
	}

	UE_LOG(LogVRLoading, Display, TEXT("Preload finished: %s (%s) after %.2fs"),
		*PackageName.ToString(), bOk ? TEXT("Succeeded") : TEXT("Failed/Canceled"),
		FPlatformTime::Seconds() - PreloadStartSeconds);
}

void UVRLoadingScreenSubsystem::ClearPreloadReferences()
{
	PreloadedPackage = nullptr;
	PreloadedWorld = nullptr;
	PreloadPackageName = NAME_None;
	PreloadRequestId = INDEX_NONE;
	bPreloadFinished = true;
	bPreloadSucceeded = false;
}

void UVRLoadingScreenSubsystem::RefreshProgressWidget(double Now, bool bForce)
{
	if (!bVRLayerActive)
	{
		return;
	}
	if (!bForce && (Now - LastWidgetRefreshSeconds) < WidgetRefreshInterval)
	{
		return;
	}
	LastWidgetRefreshSeconds = Now;

	if (TravelPhase == EVRTravelPhase::Preloading)
	{
		if (bPreloadFinished)
		{
			CurrentProgress = bPreloadSucceeded ? 1.f : -1.f;
		}
		else
		{
			const float Percent = PreloadPackageName.IsNone() ? -1.f : GetAsyncLoadPercentage(PreloadPackageName);
			CurrentProgress = (Percent >= 0.f) ? FMath::Clamp(Percent / 100.f, 0.f, 1.f) : -1.f;
		}
	}

	// No flush: render commands are executed in order, the layer copy of the next frame sees the new pixels.
	RenderLoadingWidget(nullptr, /*bFlush=*/false);
}

// ============================================================================================
// Public API
// ============================================================================================

void UVRLoadingScreenSubsystem::OpenLevelWithLoadingScreen(FName LevelName, bool bAbsolute, FString Options)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("OpenLevelWithLoadingScreen: no world"));
		return;
	}

	// OpenLevel only sets FWorldContext::TravelURL. In VR, HandleWorldPostActorTick picks it up in the same frame.
	bForceInterceptNext = true;
	UE_LOG(LogVRLoading, Display, TEXT("OpenLevelWithLoadingScreen: %s"), *LevelName.ToString());
	UGameplayStatics::OpenLevel(World, LevelName, bAbsolute, Options);
}

void UVRLoadingScreenSubsystem::PreviewLoadingScreen(float Seconds)
{
	if (!IsHMDActive())
	{
		UE_LOG(LogVRLoading, Warning, TEXT("PreviewLoadingScreen: no active HMD, nothing to show"));
		LogXRState(TEXT("PreviewLoadingScreen"));
		return;
	}

	UE_LOG(LogVRLoading, Display, TEXT("PreviewLoadingScreen: showing for %.1fs"), Seconds);
	ShowVRLoadingScreen(/*bBlockingPhase=*/false);

	CancelScheduledHide();
	HideTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateWeakLambda(this, [this](float) -> bool
		{
			HideTickerHandle.Reset();
			HideVRLoadingScreen();
			return false;
		}),
		FMath::Max(Seconds, 0.5f));
}

// ============================================================================================
// Widget (flat screen + VR texture)
// ============================================================================================

TSharedRef<SWidget> UVRLoadingScreenSubsystem::BuildLoadingWidget(bool bForVR) const
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();

	if (!bForVR)
	{
		// Unchanged flat-screen widget (movie player)
		return SNew(SBorder)
			.BorderImage(FCoreStyle::Get().GetBrush("WhiteBrush"))
			.BorderBackgroundColor(Settings->BackgroundColor)
			.Padding(0.f)
			[
				SNew(SOverlay)
				+ SOverlay::Slot()
				.HAlign(HAlign_Center)
				.VAlign(VAlign_Center)
				[
					SNew(STextBlock)
					.Text(FText::FromString(Settings->LoadingText))
					.ColorAndOpacity(FLinearColor::White)
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 36))
				]
				+ SOverlay::Slot()
				.HAlign(HAlign_Right)
				.VAlign(VAlign_Bottom)
				.Padding(40.f)
				[
					SNew(SCircularThrobber)
					.Radius(24.f)
				]
			];
	}

	// VR: big text in the middle of a fully opaque backdrop. Animated dots + optional percentage.
	FString Title = Settings->LoadingText;
	Title.TrimEndInline();
	while (Title.EndsWith(TEXT(".")))
	{
		Title.LeftChopInline(1);
	}
	const int32 DotCount = static_cast<int32>(FMath::Fmod(FPlatformTime::Seconds() * 2.0, 4.0));
	Title += FString::ChrN(DotCount, TEXT('.'));
	Title += FString::ChrN(3 - DotCount, TEXT(' '));

	FString Sub;
	if (CurrentProgress >= 0.f)
	{
		Sub = FString::Printf(TEXT("%d%%"), FMath::Clamp(FMath::RoundToInt(CurrentProgress * 100.f), 0, 100));
	}

	return SNew(SBorder)
		.BorderImage(FCoreStyle::Get().GetBrush("WhiteBrush"))
		.BorderBackgroundColor(Settings->BackgroundColor)
		.Padding(0.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			.HAlign(HAlign_Center)
			.VAlign(VAlign_Center)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Center)
				[
					SNew(STextBlock)
					.Text(FText::FromString(Title))
					.ColorAndOpacity(FLinearColor::White)
					.Font(FCoreStyle::GetDefaultFontStyle("Bold", 56))
				]
				+ SVerticalBox::Slot()
				.AutoHeight()
				.HAlign(HAlign_Center)
				.Padding(0.f, 16.f, 0.f, 0.f)
				[
					SNew(STextBlock)
					.Text(FText::FromString(Sub))
					.ColorAndOpacity(FLinearColor(0.75f, 0.75f, 0.75f, 1.f))
					.Font(FCoreStyle::GetDefaultFontStyle("Regular", 40))
				]
			]
		];
}

bool UVRLoadingScreenSubsystem::RenderLoadingWidget(TArray<FColor>* OutPixels, bool bFlush)
{
	if (!VRRenderTarget)
	{
		VRRenderTarget = NewObject<UTextureRenderTarget2D>(this);
		VRRenderTarget->InitCustomFormat(SplashWidth, SplashHeight, PF_B8G8R8A8, false);
		VRRenderTarget->UpdateResourceImmediate(true);
	}

	if (!WidgetRenderer.IsValid())
	{
		WidgetRenderer = MakeShared<FWidgetRenderer>(true);
	}

	WidgetRenderer->DrawWidget(VRRenderTarget, BuildLoadingWidget(/*bForVR=*/true), FVector2D(SplashWidth, SplashHeight), 0.f);

	if (bFlush || OutPixels)
	{
		FlushRenderingCommands();
	}

	if (!VRRenderTarget->GetResource())
	{
		UE_LOG(LogVRLoading, Warning, TEXT("Render target has no resource"));
		return false;
	}

	if (OutPixels)
	{
		FTextureRenderTargetResource* RTResource = VRRenderTarget->GameThread_GetRenderTargetResource();
		if (!RTResource || !RTResource->ReadPixels(*OutPixels) || OutPixels->Num() != SplashWidth * SplashHeight)
		{
			UE_LOG(LogVRLoading, Warning, TEXT("Could not read back loading widget pixels"));
			return false;
		}

		int32 LitPixels = 0;
		for (const FColor& C : *OutPixels)
		{
			if (C.R > 16 || C.G > 16 || C.B > 16) { ++LitPixels; }
		}
		UE_LOG(LogVRLoading, Display, TEXT("Widget rendered: %d lit pixels of %d"), LitPixels, OutPixels->Num());
	}
	return true;
}

// ============================================================================================
// VR
// ============================================================================================

bool UVRLoadingScreenSubsystem::IsHMDActive() const
{
	if (!GEngine || !GEngine->XRSystem.IsValid())
	{
		return false;
	}

	IHeadMountedDisplay* HMD = GEngine->XRSystem->GetHMDDevice();
	if (!HMD || !HMD->IsHMDEnabled())
	{
		return false;
	}

#if PLATFORM_ANDROID
	// Standalone headset (Quest): the device itself is the HMD. Do not additionally require IsStereoEnabled(),
	// it can still be false very early during startup.
	return true;
#else
	return GEngine->StereoRenderingDevice.IsValid() && GEngine->StereoRenderingDevice->IsStereoEnabled();
#endif
}

void UVRLoadingScreenSubsystem::LogXRState(const TCHAR* Where) const
{
	auto YN = [](bool b) { return b ? TEXT("yes") : TEXT("no"); };

	IXRTrackingSystem* XR = (GEngine && GEngine->XRSystem.IsValid()) ? GEngine->XRSystem.Get() : nullptr;
	IHeadMountedDisplay* HMD = XR ? XR->GetHMDDevice() : nullptr;
	IStereoRendering* Stereo = (GEngine && GEngine->StereoRenderingDevice.IsValid()) ? GEngine->StereoRenderingDevice.Get() : nullptr;
	IStereoLayers* Layers = Stereo ? Stereo->GetStereoLayers() : nullptr;
	IXRLoadingScreen* XRLoading = XR ? XR->GetLoadingScreen() : nullptr;

	UE_LOG(LogVRLoading, Display,
		TEXT("[%s] XR system: %s | HMD device: %s | HMD enabled: %s | HMD connected: %s | stereo device: %s | stereo enabled: %s | stereo layers: %s | XR loading screen: %s | RHI: %s"),
		Where,
		XR ? *XR->GetSystemName().ToString() : TEXT("none"),
		YN(HMD != nullptr),
		YN(HMD && HMD->IsHMDEnabled()),
		YN(HMD && HMD->IsHMDConnected()),
		YN(Stereo != nullptr),
		YN(Stereo && Stereo->IsStereoEnabled()),
		YN(Layers != nullptr),
		YN(XRLoading != nullptr),
		GDynamicRHI ? GDynamicRHI->GetName() : TEXT("none"));
}

FVector2D UVRLoadingScreenSubsystem::GetQuadSizeCm() const
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	const float FovRadians = FMath::DegreesToRadians(FMath::Clamp(Settings->VRQuadFOVDegrees, 30.f, 170.f));
	const float Width = 2.f * Settings->VRDistanceCm * FMath::Tan(FovRadians * 0.5f);
	return FVector2D(Width, Width * 9.f / 16.f);
}

void UVRLoadingScreenSubsystem::ShowVRLoadingScreen(bool bBlockingPhase)
{
	CancelScheduledHide();

	if (!bVRLayerActive && !bXRSplashActive)
	{
		ShowTimeSeconds = FPlatformTime::Seconds();
		CurrentProgress = -1.f;
	}

	const EVRLoadingPresentation Mode = UVRLoadingScreenSettings::Get()->VRPresentation;

	// 1) Stereo layer: visible as long as frames are being rendered (fade + async preload phase).
	if (Mode != EVRLoadingPresentation::XRSplashOnly)
	{
		ShowVRLayer();
	}

	// 2) XR runtime loading screen: extra safety net for the blocking part (or the fallback if no stereo layer could be made).
	const bool bWantSplash =
		(Mode == EVRLoadingPresentation::XRSplashOnly)
		|| (Mode == EVRLoadingPresentation::Auto && (bBlockingPhase || !bVRLayerActive));

	if (bWantSplash && !bXRSplashActive)
	{
		if (!TryShowXRSplash() && Mode == EVRLoadingPresentation::XRSplashOnly)
		{
			UE_LOG(LogVRLoading, Warning, TEXT("VRPresentation=XRSplashOnly but the XR runtime could not show a splash"));
		}
	}

	if (!bVRLayerActive && !bXRSplashActive)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("NOTHING could be shown: neither a stereo layer nor an XR loading screen is available"));
	}
}

bool UVRLoadingScreenSubsystem::TryShowXRSplash()
{
	IXRLoadingScreen* XRLoading = (GEngine && GEngine->XRSystem.IsValid()) ? GEngine->XRSystem->GetLoadingScreen() : nullptr;
	if (!XRLoading)
	{
		UE_LOG(LogVRLoading, Display, TEXT("XR runtime has no IXRLoadingScreen"));
		return false;
	}

	if (!BuildSplashTexture()
		|| !VRSplashTexture
		|| !VRSplashTexture->GetResource()
		|| !VRSplashTexture->GetResource()->TextureRHI.IsValid())
	{
		UE_LOG(LogVRLoading, Warning, TEXT("Could not build splash texture for XR loading screen"));
		return false;
	}

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();

	IXRLoadingScreen::FSplashDesc Splash;
	Splash.Texture = VRSplashTexture->GetResource()->TextureRHI;
	Splash.Transform = FTransform(FVector(Settings->VRDistanceCm, 0.f, 0.f));
	Splash.QuadSize = GetQuadSizeCm();
	Splash.bIgnoreAlpha = true;

	XRLoading->ClearSplashes();
	XRLoading->AddSplash(Splash);
	XRLoading->ShowLoadingScreen();
	bXRSplashActive = true;
	UE_LOG(LogVRLoading, Display, TEXT("XR loading screen SHOWN"));
	return true;
}

bool UVRLoadingScreenSubsystem::BuildSplashTexture()
{
	TArray<FColor> Pixels;
	if (!RenderLoadingWidget(&Pixels, true))
	{
		return false;
	}

	if (!VRSplashTexture)
	{
		VRSplashTexture = UTexture2D::CreateTransient(SplashWidth, SplashHeight, PF_B8G8R8A8);
		if (!VRSplashTexture)
		{
			return false;
		}
		VRSplashTexture->SRGB = true;
		VRSplashTexture->NeverStream = true;
		VRSplashTexture->Filter = TF_Bilinear;
		VRSplashTexture->UpdateResource();
	}

	FTexture2DMipMap& Mip = VRSplashTexture->GetPlatformData()->Mips[0];
	void* Data = Mip.BulkData.Lock(LOCK_READ_WRITE);
	FMemory::Memcpy(Data, Pixels.GetData(), SplashWidth * SplashHeight * sizeof(FColor));
	Mip.BulkData.Unlock();
	VRSplashTexture->UpdateResource();
	FlushRenderingCommands();
	return true;
}

void UVRLoadingScreenSubsystem::ShowVRLayer()
{
	if (bVRLayerActive)
	{
		return;
	}

	IStereoLayers* StereoLayers = (GEngine && GEngine->StereoRenderingDevice.IsValid())
		? GEngine->StereoRenderingDevice->GetStereoLayers() : nullptr;
	if (!StereoLayers)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("HMD has no stereo layer support, cannot show VR stereo layer"));
		return;
	}

	if (!RenderLoadingWidget())
	{
		return;
	}

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	const FTextureRHIRef TextureRHI = VRRenderTarget->GetResource()->TextureRHI;
	if (!TextureRHI.IsValid())
	{
		UE_LOG(LogVRLoading, Warning, TEXT("Render target has no RHI texture, cannot create stereo layer"));
		return;
	}

	// Opaque, head-locked quad in front of the eyes (units are cm). It is wide enough to cover the whole FOV,
	// so it also acts as the black backdrop and does not depend on the camera fade working.
	IStereoLayers::FLayerDesc Desc;
	Desc.Transform = FTransform(FVector(Settings->VRDistanceCm, 0.f, 0.f));
	Desc.QuadSize = GetQuadSizeCm();
	Desc.PositionType = IStereoLayers::FaceLocked;
	Desc.Priority = 1000;
	Desc.Texture = TextureRHI;
	// Bind the same texture to BOTH eyes explicitly.
	Desc.LeftTexture = TextureRHI;
	Desc.Flags = IStereoLayers::LAYER_FLAG_TEX_NO_ALPHA_CHANNEL
		| IStereoLayers::LAYER_FLAG_TEX_CONTINUOUS_UPDATE;

	VRLayerId = StereoLayers->CreateLayer(Desc);
	if (VRLayerId == 0)
	{
		UE_LOG(LogVRLoading, Warning, TEXT("CreateLayer returned an invalid layer id"));
		return;
	}
	// Without this the runtime may never copy our texture into the layer swapchain -> empty/black layer.
	StereoLayers->MarkTextureForUpdate(VRLayerId);

	bVRLayerActive = true;
	UE_LOG(LogVRLoading, Display, TEXT("VR stereo layer SHOWN (id %u, quad %.0f x %.0f cm at %.0f cm)"),
		VRLayerId, Desc.QuadSize.X, Desc.QuadSize.Y, Settings->VRDistanceCm);
}

void UVRLoadingScreenSubsystem::HideVRLayer()
{
	if (!bVRLayerActive)
	{
		return;
	}

	if (GEngine && GEngine->StereoRenderingDevice.IsValid())
	{
		if (IStereoLayers* StereoLayers = GEngine->StereoRenderingDevice->GetStereoLayers())
		{
			StereoLayers->DestroyLayer(VRLayerId);
		}
	}
	VRLayerId = 0;
	bVRLayerActive = false;
	UE_LOG(LogVRLoading, Display, TEXT("VR stereo layer HIDDEN"));
}

void UVRLoadingScreenSubsystem::ScheduleHide()
{
	if (!bVRLayerActive && !bXRSplashActive)
	{
		if (bWorldFadedOut)
		{
			FinishAndHide(); // nothing to hide, but the world is still faded to black
		}
		return;
	}

	CancelScheduledHide();

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	const double Now = FPlatformTime::Seconds();
	const double HideAt = FMath::Max(ShowTimeSeconds + Settings->MinDisplayTime, Now + Settings->PostLoadHoldSeconds);
	const double Remaining = HideAt - Now;

	if (Remaining > 0.0)
	{
		UE_LOG(LogVRLoading, Display, TEXT("Keeping VR loading screen for another %.2fs (MinDisplayTime / PostLoadHold)"), Remaining);
		HideTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateWeakLambda(this, [this](float) -> bool
			{
				HideTickerHandle.Reset();
				FinishAndHide();
				return false;
			}),
			static_cast<float>(Remaining));
	}
	else
	{
		FinishAndHide();
	}
}

void UVRLoadingScreenSubsystem::FinishAndHide()
{
	// Start the fade-in on the NEW world first, so the first visible frame after the layer is gone is already black.
	if (bWorldFadedOut)
	{
		bWorldFadedOut = false;
		if (UWorld* World = GetWorld())
		{
			if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
			{
				if (PC->PlayerCameraManager)
				{
					PC->PlayerCameraManager->StartCameraFade(1.f, 0.f, UVRLoadingScreenSettings::Get()->FadeInSeconds,
						FLinearColor::Black, false, false);
				}
			}
		}
	}

	HideVRLoadingScreen();
}

void UVRLoadingScreenSubsystem::CancelScheduledHide()
{
	if (HideTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(HideTickerHandle);
		HideTickerHandle.Reset();
	}
}

void UVRLoadingScreenSubsystem::HideVRLoadingScreen()
{
	CancelScheduledHide();

	if (bXRSplashActive && GEngine && GEngine->XRSystem.IsValid())
	{
		if (IXRLoadingScreen* XRLoading = GEngine->XRSystem->GetLoadingScreen())
		{
			XRLoading->HideLoadingScreen();
			XRLoading->ClearSplashes();
		}
		UE_LOG(LogVRLoading, Display, TEXT("XR loading screen HIDDEN"));
	}
	bXRSplashActive = false;

	HideVRLayer();
}