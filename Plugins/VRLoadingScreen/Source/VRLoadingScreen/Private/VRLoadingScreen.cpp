// Copyright Epic Games, Inc. All Rights Reserved.

#include "VRLoadingScreen.h"

DEFINE_LOG_CATEGORY(LogVRLoading);

#define LOCTEXT_NAMESPACE "FVRLoadingScreenModule"

void FVRLoadingScreenModule::StartupModule()
{
	// If you never see this line, the plugin is not enabled / not built / not being loaded.
	UE_LOG(LogVRLoading, Display, TEXT("VRLoadingScreen module STARTED"));
}

void FVRLoadingScreenModule::ShutdownModule()
{
	UE_LOG(LogVRLoading, Display, TEXT("VRLoadingScreen module SHUTDOWN"));
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FVRLoadingScreenModule, VRLoadingScreen)