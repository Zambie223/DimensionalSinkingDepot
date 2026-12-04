#pragma once

#include "CoreMinimal.h"

#include <atomic>

class AActor;
class AFGCentralStorageContainer;
class AFGCentralStorageSubsystem;
class AFGResourceSinkSubsystem;
class UClass;

namespace SinkingDepot
{
	/** True for our buildable (exact class, checked by name and package so it is cheap and needs no loaded-class lookup). */
	bool IsSinkingDepot(const AActor* Actor);

	/** True for the vanilla Dimensional Depot Uploader (exact class; subclasses from other mods are not included). */
	bool IsVanillaUploader(const AActor* Actor);

	/** The same two checks on a class (exact class, by name and package). */
	bool IsSinkingDepotClass(const UClass* Class);
	bool IsVanillaUploaderClass(const UClass* Class);
}

namespace SinkingDepot::Overflow
{
	/**
	 * State shared between the game thread (writes) and factory ticks (reads), which may run off the game thread.
	 * The subsystem pointers are set by ASinkingDepotSubsystem on the server and cleared when its world ends.
	 */
	struct FRuntime
	{
		std::atomic<AFGCentralStorageSubsystem*> Depot{nullptr};
		std::atomic<AFGResourceSinkSubsystem*> Sink{nullptr};
		std::atomic<bool> bSinkWhenUploaderCantKeepUp{true};
		std::atomic<bool> bRequirePower{false};
		/** Normal uploaders sink overflow too, by the same rules, never needing power. */
		std::atomic<bool> bVanillaUploadersSink{false};
		/** MW drawn while sinking when power is required (the AWESOME Sink's own value, read at startup). */
		std::atomic<float> PowerMW{30.0f};

		/** Items sunk because the depot was at its limit for them. */
		std::atomic<int64> SunkDepotFull{0};
		/** Items sunk because the uploader had no room for them (depot not full; only with the setting on). */
		std::atomic<int64> SunkCantKeepUp{0};
		/** Items taken off a belt whose sink call then failed: put back into the uploader, or lost if there was no room. */
		std::atomic<int64> ReturnedToBuffer{0};
		std::atomic<int64> Lost{0};
	};

	FRuntime& Runtime();

	/** Installs the after-hook on AFGCentralStorageContainer::Factory_Tick (the sinking). Packaged game only. */
	void InstallHook();

	/**
	 * Everyone, from the module's single BeginPlay hook; Building must be a Sinking Depot. Links the building's extra
	 * power connector to its power info.
	 */
	void OnBuildingBeginPlay(AFGCentralStorageContainer* Building);

	/**
	 * Server side, game thread, once a frame: re-reads the depot count and limit and the sinkability of every item the
	 * factory ticks have asked about, through the (hookable) subsystem methods, for the factory-tick hook to look up.
	 * Returns how many items it refreshed.
	 */
	int32 RefreshItemStates();

	/** Server side, game thread: forgets every item state (world end). */
	void ClearItemStates();

	/** Server side, game thread: true if this building is unpowered while power is required (for the status command). */
	bool IsBlockedByPower(const AActor* Building);

	/**
	 * Server side, game thread: true if the building's power connector is wired to a circuit that has power and no
	 * tripped fuse. Asks the circuit, not the building's own power info, because UFGPowerInfoComponent::HasPower
	 * means "has enough of the power it requests" and the building requests nothing while it isn't sinking.
	 */
	bool HasGridPower(AActor* Building);

	/** Server side, game thread: refreshes the powered set the factory-tick hook reads (called twice a second). */
	void RefreshPowered(UWorld* World);

	/**
	 * Server side, game thread: the Sinking Depots that sank something within the last HoldSeconds, for the grinder
	 * window indicator. Also forgets buildings that are gone or have been idle for longer.
	 */
	void CollectActive(double HoldSeconds, TArray<AActor*>& OutActive);
}
