// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Modules/ModuleManager.h"
#include "Logging/LogMacros.h"

/** Shared log category for the whole plugin. Filter on "LogVRLoading" in the Output Log. */
DECLARE_LOG_CATEGORY_EXTERN(LogVRLoading, Log, All);

class FVRLoadingScreenModule : public IModuleInterface
{
public:

	/** IModuleInterface implementation */
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
};