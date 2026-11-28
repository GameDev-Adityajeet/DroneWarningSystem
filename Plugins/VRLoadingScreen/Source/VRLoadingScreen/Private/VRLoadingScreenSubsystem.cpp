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
#include "MoviePlayer.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Images/SThrobber.h"
#include "IXRTrackingSystem.h"
#include "IHeadMountedDisplay.h"
#include "StereoRendering.h"
#include "IStereoLayers.h"
#include "IXRLoadingScreen.h"
#include "Slate/WidgetRenderer.h"
#include "RenderingThread.h"
#include "Kismet/GameplayStatics.h"
#include "GameFramework/PlayerController.h"
#include "Camera/PlayerCameraManager.h"
#include "HAL/PlatformTime.h"

namespace
{
	constexpr int32 SplashWidth = 1920;
	constexpr int32 SplashHeight = 1080;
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
}

void UVRLoadingScreenSubsystem::Deinitialize()
{
	FCoreUObjectDelegates::PreLoadMapWithContext.Remove(PreLoadHandle);
	FCoreUObjectDelegates::PostLoadMapWithWorld.Remove(PostLoadHandle);
	if (GEngine)
	{
		GEngine->OnTravelFailure().Remove(TravelFailureHandle);
	}
	if (PrepareHandle.IsValid() && GetMoviePlayer())
	{
		GetMoviePlayer()->OnPrepareLoadingScreen().Remove(PrepareHandle);
	}

	if (TravelTickerHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TravelTickerHandle);
		TravelTickerHandle.Reset();
	}

	HideVRLoadingScreen();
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

	const bool bHMD = IsHMDActive();
	UE_LOG(LogVRLoading, Display, TEXT("HMD active: %s | XR system: %s | enabled in settings: %s"),
		bHMD ? TEXT("yes") : TEXT("no"),
		(GEngine && GEngine->XRSystem.IsValid()) ? *GEngine->XRSystem->GetSystemName().ToString() : TEXT("none"),
		UVRLoadingScreenSettings::Get()->bEnabled ? TEXT("yes") : TEXT("no"));

	if (UVRLoadingScreenSettings::Get()->bEnabled && bHMD)
	{
		// If OpenLevelWithLoadingScreen was used, this is a no-op (already showing, frames already rendered).
		// For engine-initiated travel this is best-effort: it only reaches the headset if the XR runtime
		// has its own splash/loading-screen support, because no more frames are rendered during the load.
		ShowVRLoadingScreen();
	}
}

void UVRLoadingScreenSubsystem::HandlePostLoadMap(UWorld* LoadedWorld)
{
	if (!bIsLoading || !LoadedWorld || LoadedWorld->GetGameInstance() != GetGameInstance())
	{
		return;
	}

	bIsLoading = false;
	UE_LOG(LogVRLoading, Display, TEXT("Load FINISHED: %s"), *LoadedWorld->GetMapName());

	ScheduleHide();
}

void UVRLoadingScreenSubsystem::HandleTravelFailure(UWorld* World, ETravelFailure::Type FailureType, const FString& ErrorString)
{
	UE_LOG(LogVRLoading, Warning, TEXT("Travel failed (%s), removing loading screen"), *ErrorString);
	bIsLoading = false;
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
	Attributes.WidgetLoadingScreen = BuildFlatWidget();

	GetMoviePlayer()->SetupLoadingScreen(Attributes);
	UE_LOG(LogVRLoading, Display, TEXT("Flat loading screen prepared"));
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

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	if (!Settings->bEnabled || !IsHMDActive() || Settings->PreTravelDelay <= 0.f)
	{
		UE_LOG(LogVRLoading, Display, TEXT("OpenLevelWithLoadingScreen: opening %s directly (no VR screen needed)"), *LevelName.ToString());
		UGameplayStatics::OpenLevel(World, LevelName, bAbsolute, Options);
		return;
	}

	if (TravelTickerHandle.IsValid())
	{
		UE_LOG(LogVRLoading, Warning, TEXT("OpenLevelWithLoadingScreen: a travel is already pending, ignoring"));
		return;
	}

	UE_LOG(LogVRLoading, Display, TEXT("OpenLevelWithLoadingScreen: showing VR screen, opening %s in %.2fs"),
		*LevelName.ToString(), Settings->PreTravelDelay);

	ShowVRLoadingScreen();

	// Fade the world out while the (compositor-side) loading layer is visible.
	if (APlayerController* PC = UGameplayStatics::GetPlayerController(World, 0))
	{
		if (PC->PlayerCameraManager)
		{
			PC->PlayerCameraManager->StartCameraFade(0.f, 1.f, Settings->PreTravelDelay * 0.5f,
				FLinearColor::Black, false, true);
		}
	}

	TWeakObjectPtr<UWorld> WeakWorld(World);
	TravelTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateWeakLambda(this, [this, WeakWorld, LevelName, bAbsolute, Options](float) -> bool
		{
			TravelTickerHandle.Reset();
			if (UWorld* W = WeakWorld.Get())
			{
				UE_LOG(LogVRLoading, Display, TEXT("Starting level load: %s"), *LevelName.ToString());
				UGameplayStatics::OpenLevel(W, LevelName, bAbsolute, Options);
			}
			return false; // one-shot
		}),
		Settings->PreTravelDelay);
}

// ============================================================================================
// Flat widget (also rendered into the VR texture)
// ============================================================================================

TSharedRef<SWidget> UVRLoadingScreenSubsystem::BuildFlatWidget() const
{
	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();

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

bool UVRLoadingScreenSubsystem::RenderLoadingWidget(TArray<FColor>* OutPixels)
{
	if (!VRRenderTarget)
	{
		VRRenderTarget = NewObject<UTextureRenderTarget2D>(this);
		VRRenderTarget->InitCustomFormat(SplashWidth, SplashHeight, PF_B8G8R8A8, false);
		VRRenderTarget->UpdateResourceImmediate(true);
	}

	{
		FWidgetRenderer WidgetRenderer(true);
		WidgetRenderer.DrawWidget(VRRenderTarget, BuildFlatWidget(), FVector2D(SplashWidth, SplashHeight), 0.f);
	}
	FlushRenderingCommands();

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
	return GEngine
		&& GEngine->XRSystem.IsValid()
		&& GEngine->XRSystem->GetHMDDevice()
		&& GEngine->XRSystem->GetHMDDevice()->IsHMDEnabled()
		&& GEngine->StereoRenderingDevice.IsValid()
		&& GEngine->StereoRenderingDevice->IsStereoEnabled();
}

void UVRLoadingScreenSubsystem::ShowVRLoadingScreen()
{
	CancelScheduledHide();

	if (bVRLayerActive || bXRSplashActive)
	{
		return; // already visible
	}

	ShowTimeSeconds = FPlatformTime::Seconds();
	const EVRLoadingPresentation Mode = UVRLoadingScreenSettings::Get()->VRPresentation;

	if (Mode != EVRLoadingPresentation::StereoLayerOnly)
	{
		if (TryShowXRSplash())
		{
			return;
		}
		if (Mode == EVRLoadingPresentation::XRSplashOnly)
		{
			UE_LOG(LogVRLoading, Warning, TEXT("VRPresentation=XRSplashOnly but the XR runtime could not show a splash"));
			return;
		}
	}

	ShowVRLayer();
}

bool UVRLoadingScreenSubsystem::TryShowXRSplash()
{
	IXRLoadingScreen* XRLoading = (GEngine && GEngine->XRSystem.IsValid()) ? GEngine->XRSystem->GetLoadingScreen() : nullptr;
	if (!XRLoading)
	{
		UE_LOG(LogVRLoading, Display, TEXT("XR runtime has no IXRLoadingScreen, will use stereo layer"));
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
	Splash.QuadSize = FVector2D(Settings->VRQuadWidthCm, Settings->VRQuadWidthCm * 9.f / 16.f);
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
	if (!RenderLoadingWidget(&Pixels))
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
		UE_LOG(LogVRLoading, Warning, TEXT("HMD has no stereo layer support, cannot show VR loading screen"));
		return;
	}

	if (!RenderLoadingWidget())
	{
		return;
	}

	const UVRLoadingScreenSettings* Settings = UVRLoadingScreenSettings::Get();
	const FTextureRHIRef TextureRHI = VRRenderTarget->GetResource()->TextureRHI;

	// Head-locked quad in front of the eyes (units are cm)
	IStereoLayers::FLayerDesc Desc;
	Desc.Transform = FTransform(FVector(Settings->VRDistanceCm, 0.f, 0.f));
	Desc.QuadSize = FVector2D(Settings->VRQuadWidthCm, Settings->VRQuadWidthCm * 9.f / 16.f);
	Desc.PositionType = IStereoLayers::FaceLocked;
	Desc.Priority = 1000;
	Desc.Texture = TextureRHI;
	// Bind the same texture to BOTH eyes explicitly. Relying on a mono layer is what can end up
	// visible in only one eye on some runtimes.
	Desc.LeftTexture = TextureRHI;
	Desc.Flags = IStereoLayers::LAYER_FLAG_TEX_NO_ALPHA_CHANNEL
		| IStereoLayers::LAYER_FLAG_TEX_CONTINUOUS_UPDATE;

	VRLayerId = StereoLayers->CreateLayer(Desc);
	// Without this the runtime may never copy our texture into the layer swapchain -> empty/black layer.
	StereoLayers->MarkTextureForUpdate(VRLayerId);

	bVRLayerActive = true;
	UE_LOG(LogVRLoading, Display, TEXT("VR stereo layer SHOWN (id %u)"), VRLayerId);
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
	bVRLayerActive = false;
	UE_LOG(LogVRLoading, Display, TEXT("VR stereo layer HIDDEN"));
}

void UVRLoadingScreenSubsystem::ScheduleHide()
{
	if (!bVRLayerActive && !bXRSplashActive)
	{
		return;
	}

	CancelScheduledHide();

	const double Elapsed = FPlatformTime::Seconds() - ShowTimeSeconds;
	const double Remaining = UVRLoadingScreenSettings::Get()->MinDisplayTime - Elapsed;

	if (Remaining > 0.0)
	{
		UE_LOG(LogVRLoading, Display, TEXT("Keeping VR loading screen for another %.2fs (MinDisplayTime)"), Remaining);
		HideTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateWeakLambda(this, [this](float) -> bool
			{
				HideTickerHandle.Reset();
				HideVRLoadingScreen();
				return false;
			}),
			static_cast<float>(Remaining));
	}
	else
	{
		HideVRLoadingScreen();
	}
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