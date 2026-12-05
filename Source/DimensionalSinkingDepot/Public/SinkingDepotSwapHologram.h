#pragma once

#include "CoreMinimal.h"
#include "Hologram/FGStackableStorageHologram.h"
#include "SinkingDepotSwapHologram.generated.h"

class AFGCentralStorageContainer;

/**
 * Build gun hologram of both the Dimensional Sinking Depot and the vanilla Dimensional Depot Uploader (put on both
 * build classes at startup in place of AFGStackableStorageHologram, which it extends).
 *
 * It adds an in-place swap, gated like the game's splitter upgrades: only while the build gun's guideline-snap
 * modifier is held does aiming at the other kind (Sinking Depot <-> vanilla uploader) replace that building. Without
 * the modifier, or aimed at anything else, it behaves exactly like the vanilla hologram, stacking included.
 *
 * The game's build gun does the rest of an upgrade: it charges the new building, refunds the old one (including its
 * power wires' cable) and dismantles it. Construct moves the buffered items and the belt over before that, so the
 * refund doesn't hand the items to the player as well.
 */
UCLASS()
class DIMENSIONALSINKINGDEPOT_API ASinkingDepotSwapHologram : public AFGStackableStorageHologram
{
	GENERATED_BODY()

public:
	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;
	virtual bool TryUpgrade(const FHitResult& HitResult) override;
	virtual AActor* GetUpgradedActor() const override;
	virtual AActor* Construct(TArray<AActor*>& OutChildren, FNetConstructionID ConstructionID) override;

	/**
	 * Makes this the hologram class of both buildings (game thread, on every machine, before anything is built).
	 * Skips a building whose hologram class isn't the vanilla AFGStackableStorageHologram (another mod changed it)
	 * and logs that. Returns how many of the two now use it.
	 * The change lives on the Blueprint classes' default objects, so the classes must stay loaded: a map load purges
	 * unreferenced packages and reloads them from disk with the original value (chain 04d: set at startup, gone by the
	 * time the game world existed). KeepLoaded gets both classes; the caller holds them in a UPROPERTY.
	 */
	static int32 Install(const TCHAR* When, TArray<TObjectPtr<UClass>>* KeepLoaded = nullptr);

	/** True when both buildings' default objects use this hologram class (dev checks). */
	static bool IsInstalled();

private:
	/** The building this hologram replaces, or null. Sent to the server in the construct message, like vanilla upgrade targets. */
	UPROPERTY(Replicated, CustomSerialization)
	TObjectPtr<AFGCentralStorageContainer> mSwapTarget;

	/** Whether this hologram may replace Target: the other kind of the two, and (on the server) where the hologram is. */
	bool IsValidSwapTarget(const AFGCentralStorageContainer* Target) const;
};
