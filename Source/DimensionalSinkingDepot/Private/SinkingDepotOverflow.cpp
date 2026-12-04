#include "SinkingDepotOverflow.h"

#include "SinkingDepotConstants.h"
#include "SinkingDepotLog.h"

#include "Buildables/FGBuildableFactory.h"
#include "Buildables/FGCentralStorageContainer.h"
#include "FGCentralStorageSubsystem.h"
#include "FGFactoryConnectionComponent.h"
#include "FGInventoryComponent.h"
#include "EngineUtils.h"
#include "FGCircuitSubsystem.h"
#include "FGPowerCircuit.h"
#include "FGPowerConnectionComponent.h"
#include "FGPowerInfoComponent.h"
#include "FGResourceSinkSubsystem.h"
#include "GameFramework/Actor.h"
#include "HAL/CriticalSection.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeRWLock.h"
#include "Patching/NativeHookManager.h"
#include "ItemAmount.h"
#include "Resources/FGItemDescriptor.h"
#include "UObject/UnrealType.h"
#include "UObject/Package.h"

bool SinkingDepot::IsSinkingDepotClass(const UClass* Class)
{
	static const FName ClassName(BuildClassName);
	static const FName PackageName(BuildPackageName);
	return Class && Class->GetFName() == ClassName && Class->GetPackage()->GetFName() == PackageName;
}

bool SinkingDepot::IsVanillaUploaderClass(const UClass* Class)
{
	static const FName ClassName(VanillaBuildClassName);
	static const FName PackageName(VanillaBuildPackageName);
	return Class && Class->GetFName() == ClassName && Class->GetPackage()->GetFName() == PackageName;
}

bool SinkingDepot::IsSinkingDepot(const AActor* Actor)
{
	return Actor && IsSinkingDepotClass(Actor->GetClass());
}

bool SinkingDepot::IsVanillaUploader(const AActor* Actor)
{
	return Actor && IsVanillaUploaderClass(Actor->GetClass());
}

namespace SinkingDepot::Overflow
{
	namespace
	{
		FRuntime GRuntime;

		/** When each Sinking Depot last sank something (FPlatformTime seconds). Written from factory ticks. */
		FCriticalSection GActivityLock;
		TMap<TWeakObjectPtr<AActor>, double> GLastSunk;

		/** Sinking Depots whose grid has power, refreshed on the game thread; read by factory ticks. */
		FCriticalSection GPoweredLock;
		TSet<TWeakObjectPtr<AActor>> GPowered;

		bool IsPoweredCached(AActor* Building)
		{
			FScopeLock Lock(&GPoweredLock);
			return GPowered.Contains(Building);
		}

		void RecordSinking(AActor* Building)
		{
			const double Now = FPlatformTime::Seconds();
			FScopeLock Lock(&GActivityLock);
			GLastSunk.FindOrAdd(Building) = Now;
		}

		bool SankWithin(AActor* Building, const double Seconds)
		{
			const double Now = FPlatformTime::Seconds();
			FScopeLock Lock(&GActivityLock);
			const double* Last = GLastSunk.Find(Building);
			return Last && Now - *Last <= Seconds;
		}

		/** Requests MW from the circuit, only touching the power info when the value changes. */
		void SetDraw(UFGPowerInfoComponent* Power, const float MW)
		{
			if (Power && Power->GetTargetConsumption() != MW)
			{
				Power->SetTargetConsumption(MW);
			}
		}

		/**
		 * Per item: the depot's count and limit and whether the AWESOME Sink takes it, read on the game thread once a frame
		 * (RefreshItemStates) and only looked up by factory ticks.
		 * Why: factory ticks run on worker threads (AFGBuildableSubsystem's ParallelFor). The depot and sink subsystem
		 * methods are hookable, and other mods' hooks may assume the game thread: AnyStorageDepot's hook on
		 * GetNumItemsFromCentralStorage runs a TActorIterator and asserts IsInGameThread (crash reported 2026-12-04, every
		 * version up to 0.3.2). Calling them only from the game thread keeps such hooks safe and still respects their
		 * answers. Only AddPoints_ThreadSafe (meant for factory threads) is called from the tick.
		 */
		struct FItemState
		{
			int32 Num = 0;
			int32 Limit = 0;
			bool bSinkable = false;
		};
		/** Keys are item descriptor classes; cleared when the server world ends (ClearItemStates). */
		FRWLock GItemStatesLock;
		TMap<UClass*, FItemState> GItemStates;
		/** Items a factory tick asked about that have no state yet; the next refresh adds them. */
		FCriticalSection GWantedLock;
		TSet<UClass*> GWanted;
		std::atomic<bool> GHasWanted{false};

		/**
		 * Factory tick side. False if the item has no state yet (first sight): it's requested for the next frame and the
		 * caller treats it like vanilla meanwhile (no sinking), so the worst case is one frame of normal uploader behaviour.
		 */
		bool LookupItem(const TSubclassOf<UFGItemDescriptor> Item, FItemState& Out)
		{
			UClass* Class = Item.Get();
			if (!Class)
			{
				return false;
			}
			{
				FReadScopeLock Lock(GItemStatesLock);
				if (const FItemState* State = GItemStates.Find(Class))
				{
					Out = *State;
					return true;
				}
			}
			{
				FScopeLock Lock(&GWantedLock);
				GWanted.Add(Class);
			}
			GHasWanted.store(true, std::memory_order_release);
			return false;
		}

		/**
		 * Game thread. The AWESOME Sink only takes items that can be discarded and are worth at least 1 point (per
		 * AddPoints_ThreadSafe's documentation). Checking first means unsinkable items are never offered, so the game's
		 * "could not sink" notice never fires and they simply stay in the uploader like vanilla.
		 */
		bool IsSinkable(AFGResourceSinkSubsystem* Sink, const TSubclassOf<UFGItemDescriptor> Item)
		{
			if (!Item || !UFGItemDescriptor::CanBeDiscarded(Item))
			{
				return false;
			}
			int32 Points = 0;
			EResourceSinkTrack Track = EResourceSinkTrack::RST_Default;
			return Sink->FindResourceSinkPointsForItem(Item, Points, Track) && Points >= 1;
		}

		/**
		 * Sinks every buffered stack whose item the depot can't take any more of. Runs after vanilla has uploaded this
		 * tick. Returns how many items were sunk.
		 */
		int64 SinkFullItemsFromInventory(UFGInventoryComponent* Inventory, AFGResourceSinkSubsystem* Sink)
		{
			int64 Total = 0;
			const int32 Size = Inventory->GetSizeLinear();
			for (int32 Index = 0; Index < Size; ++Index)
			{
				if (Inventory->IsIndexEmpty_Unsafe(Index)) // Index < GetSizeLinear(); skips copying empty slots.
				{
					continue;
				}
				FInventoryStack Stack;
				if (!Inventory->GetStackFromIndex(Index, Stack) || !Stack.HasItems())
				{
					continue;
				}
				const TSubclassOf<UFGItemDescriptor> Item = Stack.Item.GetItemClass();
				FItemState State;
				if (!LookupItem(Item, State) || State.Num < State.Limit || !State.bSinkable)
				{
					continue;
				}
				int32 Sunk = 0;
				while (Sunk < Stack.NumItems && Sink->AddPoints_ThreadSafe(Item))
				{
					++Sunk;
				}
				if (Sunk > 0)
				{
					Inventory->RemoveFromIndex(Index, Sunk);
					GRuntime.SunkDepotFull.fetch_add(Sunk, std::memory_order_relaxed);
					Total += Sunk;
				}
			}
			return Total;
		}

		/**
		 * Takes items straight off the input belt into the sink when they would otherwise wait: the depot is full for
		 * them (always), or the uploader has no room for them (only with the setting on). Going belt-side keeps the
		 * uploader's own buffer and upload order untouched, and works for mixed belts. Returns how many items were sunk.
		 */
		int64 SinkFromBelts(AFGCentralStorageContainer* Self, UFGInventoryComponent* Inventory, AFGResourceSinkSubsystem* Sink,
			const bool bSinkWhenCantKeepUp)
		{
			int64 Total = 0;
			TInlineComponentArray<UFGFactoryConnectionComponent*> Connections(Self);
			TArray<FInventoryItem> Waiting;
			for (UFGFactoryConnectionComponent* Input : Connections)
			{
				if (!Input || Input->GetDirection() != EFactoryConnectionDirection::FCD_INPUT || !Input->IsConnected())
				{
					continue;
				}
				for (int32 Grab = 0; Grab < MaxBeltGrabsPerTick; ++Grab)
				{
					Waiting.Reset();
					if (!Input->Factory_PeekOutput(Waiting) || Waiting.Num() == 0)
					{
						break;
					}
					const FInventoryItem& Next = Waiting[0];
					const TSubclassOf<UFGItemDescriptor> Item = Next.GetItemClass();
					FItemState State;
					if (!LookupItem(Item, State) || !State.bSinkable)
					{
						break; // Waits like vanilla.
					}
					const bool bDepotFull = State.Num >= State.Limit;
					if (!bDepotFull && !(bSinkWhenCantKeepUp && !Inventory->HasEnoughSpaceForItem(Next)))
					{
						break; // Vanilla will collect and upload it.
					}
					FInventoryItem Taken;
					float OffsetBeyond = 0.0f;
					if (!Input->Factory_GrabOutput(Taken, OffsetBeyond, Item))
					{
						break;
					}
					if (Sink->AddPoints_ThreadSafe(Taken.GetItemClass()))
					{
						(bDepotFull ? GRuntime.SunkDepotFull : GRuntime.SunkCantKeepUp).fetch_add(1, std::memory_order_relaxed);
						++Total;
						continue;
					}
					// Not expected, since sinkability was checked above. Keep the item if there is room.
					if (Inventory->AddStack(FInventoryStack(1, Taken.GetItemClass()), true) == 1)
					{
						GRuntime.ReturnedToBuffer.fetch_add(1, std::memory_order_relaxed);
					}
					else
					{
						GRuntime.Lost.fetch_add(1, std::memory_order_relaxed);
					}
					break;
				}
			}
			return Total;
		}

		void OnFactoryTick(AFGCentralStorageContainer* Self)
		{
			// Our building, or (with the setting on) a normal uploader, which then sinks like a Sinking Depot that needs no
			// power: no power check or draw, no grinder window, no activity record (that drives the grinder windows).
			const bool bOurs = SinkingDepot::IsSinkingDepot(Self);
			if (!bOurs && !(GRuntime.bVanillaUploadersSink.load(std::memory_order_relaxed) && SinkingDepot::IsVanillaUploader(Self)))
			{
				return;
			}
			if (!Self->HasAuthority())
			{
				return;
			}
			AFGCentralStorageSubsystem* Depot = GRuntime.Depot.load(std::memory_order_acquire);
			AFGResourceSinkSubsystem* Sink = GRuntime.Sink.load(std::memory_order_acquire);
			if (!Depot || !Sink || Depot->GetWorld() != Self->GetWorld())
			{
				return; // Subsystem not ready yet; behaves like a vanilla uploader meanwhile.
			}
			UFGInventoryComponent* Inventory = Self->GetStorageInventory();
			if (!Inventory)
			{
				return;
			}
			// With "require power" on, an unpowered building only uploads, like the vanilla uploader; overflow waits.
			const bool bRequirePower = bOurs && GRuntime.bRequirePower.load(std::memory_order_relaxed);
			UFGPowerInfoComponent* Power = bOurs ? Self->GetPowerInfo() : nullptr;
			if (bRequirePower && !IsPoweredCached(Self))
			{
				SetDraw(Power, 0.0f);
				return;
			}
			// Buffer first: freeing room there may let a waiting belt item fit, so it gets uploaded rather than sunk.
			int64 Sunk = SinkFullItemsFromInventory(Inventory, Sink);
			Sunk += SinkFromBelts(Self, Inventory, Sink, GRuntime.bSinkWhenUploaderCantKeepUp.load(std::memory_order_relaxed));
			if (!bOurs)
			{
				return;
			}
			if (Sunk > 0)
			{
				RecordSinking(Self);
			}
			// Like a machine, it draws power while working: while sinking, plus a short hold so gaps don't flicker.
			// bRequirePower goes first so the shared activity lock is only taken when power is actually required
			// (factory ticks run in parallel, and this runs every tick for every Sinking Depot).
			const bool bWorking = bRequirePower && (Sunk > 0 || SankWithin(Self, PowerHoldSeconds));
			SetDraw(Power, bWorking ? GRuntime.PowerMW.load(std::memory_order_relaxed) : 0.0f);
		}
	}

	FRuntime& Runtime()
	{
		return GRuntime;
	}

	void OnBuildingBeginPlay(AFGCentralStorageContainer* Building)
	{
		// Our building adds a power connector the vanilla uploader doesn't have. Link it to the building's existing
		// power info (every factory has one) if nothing else did, so wires attach to this building's consumption.
		UFGPowerInfoComponent* Power = Building->GetPowerInfo();
		TInlineComponentArray<UFGPowerConnectionComponent*> Connections(Building);
		for (UFGPowerConnectionComponent* Connection : Connections)
		{
			if (Connection && Power && !Connection->GetPowerInfo())
			{
				Connection->SetPowerInfo(Power);
			}
		}
		if (!Power && Connections.Num() > 0)
		{
			UE_LOG(LogSinkingDepot, Warning, TEXT("%s has a power connector but no power info; it can't use power"), *Building->GetName());
		}
	}

	namespace
	{
		/**
		 * AFGCentralStorageSubsystem::mStoredItems (private, TArray<FItemAmount>), found by reflection once. Null if a game
		 * update renamed or retyped it; the refresh then falls back to GetNumItemsFromCentralStorage (logged once).
		 */
		const TArray<FItemAmount>* StoredItems(const AFGCentralStorageSubsystem* Depot)
		{
			static const FArrayProperty* Property = []() -> const FArrayProperty*
			{
				const FArrayProperty* Found = FindFProperty<FArrayProperty>(AFGCentralStorageSubsystem::StaticClass(), TEXT("mStoredItems"));
				const FStructProperty* Inner = Found ? CastField<FStructProperty>(Found->Inner) : nullptr;
				if (!Inner || Inner->Struct != FItemAmount::StaticStruct())
				{
					UE_LOG(LogSinkingDepot, Warning, TEXT("AFGCentralStorageSubsystem::mStoredItems not found as TArray<FItemAmount>; "
						"the depot count comes from GetNumItemsFromCentralStorage instead (mods that widen it may make the depot look full early)"));
					return nullptr;
				}
				return Found;
			}();
			return Property ? Property->ContainerPtrToValuePtr<TArray<FItemAmount>>(Depot) : nullptr;
		}
	}

	int32 RefreshItemStates()
	{
		check(IsInGameThread());
		AFGCentralStorageSubsystem* Depot = GRuntime.Depot.load(std::memory_order_acquire);
		AFGResourceSinkSubsystem* Sink = GRuntime.Sink.load(std::memory_order_acquire);
		if (!Depot || !Sink)
		{
			return 0;
		}
		TArray<UClass*> Items;
		{
			FReadScopeLock Lock(GItemStatesLock);
			GItemStates.GetKeys(Items);
		}
		if (GHasWanted.exchange(false, std::memory_order_acq_rel))
		{
			FScopeLock Lock(&GWantedLock);
			for (UClass* Wanted : GWanted)
			{
				Items.AddUnique(Wanted);
			}
			GWanted.Reset();
		}
		if (Items.Num() == 0)
		{
			return 0;
		}
		// The depot's OWN count, read from its stored items (what vanilla's upload decision is based on), not from
		// GetNumItemsFromCentralStorage: other mods may widen that answer. AnyStorageDepot adds every storage container's
		// contents to it outside dedicated servers, which would make the depot look full early and sink items it still
		// had room for. The limit comes from GetCentralStorageItemLimit, so mods that change the limit are respected
		// (AnyStorageDepot leaves it as is). Everything is asked outside the lock and only on the game thread.
		const TArray<FItemAmount>* Stored = StoredItems(Depot);
		TMap<UClass*, int32> Counts;
		if (Stored)
		{
			Counts.Reserve(Stored->Num());
			for (const FItemAmount& Amount : *Stored)
			{
				Counts.FindOrAdd(Amount.ItemClass.Get()) += Amount.Amount;
			}
		}
		TArray<FItemState> States;
		States.SetNum(Items.Num());
		for (int32 Index = 0; Index < Items.Num(); ++Index)
		{
			const TSubclassOf<UFGItemDescriptor> Item(Items[Index]);
			States[Index].Num = Stored ? Counts.FindRef(Items[Index]) : Depot->GetNumItemsFromCentralStorage(Item);
			States[Index].Limit = Depot->GetCentralStorageItemLimit(Item);
			States[Index].bSinkable = IsSinkable(Sink, Item);
		}
		FWriteScopeLock Lock(GItemStatesLock);
		for (int32 Index = 0; Index < Items.Num(); ++Index)
		{
			GItemStates.Add(Items[Index], States[Index]);
		}
		return Items.Num();
	}

	void ClearItemStates()
	{
		{
			FWriteScopeLock Lock(GItemStatesLock);
			GItemStates.Reset();
		}
		FScopeLock Lock(&GWantedLock);
		GWanted.Reset();
		GHasWanted.store(false, std::memory_order_release);
	}

	bool IsBlockedByPower(const AActor* Building)
	{
		return GRuntime.bRequirePower.load(std::memory_order_relaxed) && !IsPoweredCached(const_cast<AActor*>(Building));
	}

	bool HasGridPower(AActor* Building)
	{
		check(IsInGameThread());
		const UFGPowerConnectionComponent* Connection = Building ? Building->FindComponentByClass<UFGPowerConnectionComponent>() : nullptr;
		if (!Connection || Connection->GetNumConnections() == 0)
		{
			return false;
		}
		AFGCircuitSubsystem* Circuits = AFGCircuitSubsystem::Get(Building->GetWorld());
		UFGPowerCircuit* Circuit = Circuits ? Circuits->FindCircuit<UFGPowerCircuit>(Connection->GetCircuitID()) : nullptr;
		return Circuit && Circuit->HasPower() && !Circuit->IsFuseTriggered();
	}

	void RefreshPowered(UWorld* World)
	{
		check(IsInGameThread());
		TSet<TWeakObjectPtr<AActor>> Powered;
		if (World && GRuntime.bRequirePower.load(std::memory_order_relaxed))
		{
			for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
			{
				if (SinkingDepot::IsSinkingDepot(*It) && HasGridPower(*It))
				{
					Powered.Add(*It);
				}
			}
		}
		FScopeLock Lock(&GPoweredLock);
		GPowered = MoveTemp(Powered);
	}

	void CollectActive(const double HoldSeconds, TArray<AActor*>& OutActive)
	{
		check(IsInGameThread());
		OutActive.Reset();
		const double Now = FPlatformTime::Seconds();
		FScopeLock Lock(&GActivityLock);
		for (auto It = GLastSunk.CreateIterator(); It; ++It)
		{
			AActor* Building = It.Key().Get();
			if (!Building || Now - It.Value() > HoldSeconds)
			{
				It.RemoveCurrent();
				continue;
			}
			OutActive.Add(Building);
		}
	}

	void InstallHook()
	{
#if !WITH_EDITOR
		// Virtual hook: SML resolves the implementation through the sample object's vtable and detours it, so every
		// uploader runs through here. Only our class does any work; vanilla uploaders pay one class-name compare.
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(AFGCentralStorageContainer::Factory_Tick, GetMutableDefault<AFGCentralStorageContainer>(),
			[](AFGCentralStorageContainer* Self, float DeltaTime)
			{
				OnFactoryTick(Self);
			});
		UE_LOG(LogSinkingDepot, Log, TEXT("Installed the uploader factory tick hook"));
#endif
	}
}
