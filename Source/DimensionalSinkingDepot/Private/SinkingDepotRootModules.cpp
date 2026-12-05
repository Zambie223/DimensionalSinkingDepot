#include "SinkingDepotRootModules.h"

#include "Configuration/ModConfiguration.h"
#include "FGSchematic.h"
#include "SinkingDepotChatCommand.h"
#include "SinkingDepotConstants.h"
#include "SinkingDepotLog.h"
#include "SinkingDepotRCO.h"
#include "SinkingDepotSubsystem.h"
#include "SinkingDepotSwapHologram.h"

USinkingDepotGameInstanceModule::USinkingDepotGameInstanceModule()
{
	bRootModule = true;
	// The per-player channel the AWESOME Sink tab prints coupons through (SML registers it on every player controller).
	RemoteCallObjects.Add(USinkingDepotRCO::StaticClass());
}

void USinkingDepotGameInstanceModule::DispatchLifecycleEvent(const ELifecyclePhase Phase)
{
	// Configurations are registered during INITIALIZATION, so add ours during CONSTRUCTION.
	// Loaded here instead of in the constructor so the mod's content is guaranteed to be mounted.
	if (Phase == ELifecyclePhase::CONSTRUCTION)
	{
		const TSoftClassPtr<UModConfiguration> ConfigClass{FSoftObjectPath(SinkingDepot::ConfigClassPath)};
		if (UClass* Loaded = ConfigClass.LoadSynchronous())
		{
			ModConfigurations.AddUnique(Loaded);
		}
		else
		{
			UE_LOG(LogSinkingDepot, Error, TEXT("Could not load the Mod Configuration %s; the overflow setting stays at its default (on)"), SinkingDepot::ConfigClassPath);
		}
	}
#if !WITH_EDITOR
	// The build gun swap's hologram, on both buildings. Every machine needs it (clients spawn their own holograms), and
	// before any world exists. Not in the editor, where it would change the placeholder assets' defaults.
	if (Phase == ELifecyclePhase::POST_INITIALIZATION)
	{
		ASinkingDepotSwapHologram::Install(TEXT("startup"), &SwapBuildClasses);
	}
#endif
	Super::DispatchLifecycleEvent(Phase);
}

USinkingDepotGameWorldModule::USinkingDepotGameWorldModule()
{
	bRootModule = true;
	ModSubsystems.Add(ASinkingDepotSubsystem::StaticClass());
	mChatCommands.Add(ASinkingDepotChatCommand::StaticClass());
}

void USinkingDepotGameWorldModule::DispatchLifecycleEvent(const ELifecyclePhase Phase)
{
	// SML registers mSchematics during INITIALIZATION (RegisterDefaultContent), so add ours during CONSTRUCTION.
	if (Phase == ELifecyclePhase::CONSTRUCTION)
	{
		const TSoftClassPtr<UFGSchematic> SchematicClass{FSoftObjectPath(SinkingDepot::SchematicClassPath)};
		if (UClass* Loaded = SchematicClass.LoadSynchronous())
		{
			mSchematics.AddUnique(Loaded);
		}
		else
		{
			UE_LOG(LogSinkingDepot, Error, TEXT("Could not load the schematic %s; the Dimensional Sinking Depot can't be unlocked"), SinkingDepot::SchematicClassPath);
		}
	}
#if !WITH_EDITOR
	// Again for each game world (idempotent): "(N set now)" > 0 here would mean the startup change was lost.
	if (Phase == ELifecyclePhase::INITIALIZATION)
	{
		ASinkingDepotSwapHologram::Install(TEXT("world"), &SwapBuildClasses);
	}
#endif
	Super::DispatchLifecycleEvent(Phase);
}
