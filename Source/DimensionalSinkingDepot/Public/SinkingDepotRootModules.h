#pragma once

#include "CoreMinimal.h"
#include "Module/GameInstanceModule.h"
#include "Module/GameWorldModule.h"
#include "SinkingDepotRootModules.generated.h"

/**
 * Root game instance module (SML discovers native root modules as well as Blueprint ones).
 * Registers the Mod Configuration asset, which has to be a Blueprint because SML's config UI widgets come from
 * its Blueprint property classes.
 */
UCLASS()
class DIMENSIONALSINKINGDEPOT_API USinkingDepotGameInstanceModule : public UGameInstanceModule
{
	GENERATED_BODY()

public:
	USinkingDepotGameInstanceModule();

	virtual void DispatchLifecycleEvent(ELifecyclePhase Phase) override;

private:
	/** The two uploader Blueprint classes carrying the build gun swap hologram, held so a map load can't unload them (and their edited defaults). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UClass>> SwapBuildClasses;
};

/** Root game world module: registers the schematic and the /sinkingdepot chat command, and spawns the server subsystem in game worlds. */
UCLASS()
class DIMENSIONALSINKINGDEPOT_API USinkingDepotGameWorldModule : public UGameWorldModule
{
	GENERATED_BODY()

public:
	USinkingDepotGameWorldModule();

	virtual void DispatchLifecycleEvent(ELifecyclePhase Phase) override;

private:
	/** Same as the game instance module's, for this world (a second hold; the swap check logs whether it had to re-set anything). */
	UPROPERTY(Transient)
	TArray<TObjectPtr<UClass>> SwapBuildClasses;
};
