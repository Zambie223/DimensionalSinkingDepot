// Development-only multiplayer check of 0.3.4, compiled only when SINKINGDEPOT_DEV_COMMANDS is 1.
// -SinkingDepotNetSwapServer (listen host or dedicated server) with -SinkingDepotNetSwapClient (one joined client): the
// client swaps with its real build gun (the swap target travels in the construct message), changes its own Mod Options
// value (which must change nothing), then sees the server's VanillaUploadersSink hide the Sinking Depot, prints coupons at
// a normal uploader and swaps once more while hidden. The server checks every swap the way the single-player regression
// does (moved items, belt, wire refund, exact cost against player + depot + buffers).
// Both sides write "[netswap] CHECK <name>: PASS|FAIL <detail>" and end with "[netswap] RESULT <passed>/<total>".
// The client's screenshots are SinkingDepotShowcase_netswap_*.png; the run scripts wait for RESULT on both sides.

#include "SinkingDepotDevCommands.h"

#if SINKINGDEPOT_DEV_COMMANDS

#include "SinkingDepotConstants.h"
#include "SinkingDepotConvert.h"
#include "SinkingDepotLog.h"
#include "SinkingDepotOverflow.h"
#include "SinkingDepotSubsystem.h"
#include "SinkingDepotSwapHologram.h"

#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildablePowerPole.h"
#include "Buildables/FGBuildableWire.h"
#include "Buildables/FGCentralStorageContainer.h"
#include "Camera/PlayerCameraManager.h"
#include "Configuration/ConfigManager.h"
#include "Configuration/Properties/ConfigPropertyBool.h"
#include "Configuration/Properties/ConfigPropertySection.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Equipment/FGBuildGun.h"
#include "Equipment/FGBuildGunBuild.h"
#include "FGBuildableSubsystem.h"
#include "FGCentralStorageSubsystem.h"
#include "FGCharacterPlayer.h"
#include "FGCircuitConnectionComponent.h"
#include "FGConstructDisqualifier.h"
#include "FGDismantleInterface.h"
#include "FGFactoryConnectionComponent.h"
#include "FGGameState.h"
#include "FGInventoryComponent.h"
#include "FGPowerConnectionComponent.h"
#include "FGRecipe.h"
#include "FGRecipeManager.h"
#include "FGResourceSinkSubsystem.h"
#include "FGSchematicManager.h"
#include "FGTutorialIntroManager.h"
#include "GameFramework/PlayerController.h"
#include "Hologram/FGHologram.h"
#include "Resources/FGItemDescriptor.h"
#include "TimerManager.h"
#include "UnrealClient.h"
#include "UObject/UnrealType.h"

// Named namespace so a unity build merging this with the other dev files can't clash with their helpers.
namespace SinkingDepot::NetSwapCheck
{
namespace
{
	constexpr const TCHAR* MercerSpherePath = TEXT("/Game/FactoryGame/Prototype/WAT/Desc_WAT2.Desc_WAT2_C");
	constexpr const TCHAR* IronPlatePath = TEXT("/Game/FactoryGame/Resource/Parts/IronPlate/Desc_IronPlate.Desc_IronPlate_C");
	constexpr const TCHAR* PowerPolePath = TEXT("/Game/FactoryGame/Buildable/Factory/PowerPoleMk1/Build_PowerPoleMk1.Build_PowerPoleMk1_C");
	constexpr const TCHAR* StorageContainerPath = TEXT("/Game/FactoryGame/Buildable/Factory/StorageContainerMk1/Build_StorageContainerMk1.Build_StorageContainerMk1_C");

	constexpr int32 CouponsGiven = 7;
	constexpr int32 MercerInBuffer = 20;
	constexpr int32 PlatesForNormal = 20;
	/** Server polls for the client's swaps every PollSeconds, for at most MaxWaitSeconds per step. */
	constexpr float PollSeconds = 0.5f;
	constexpr float MaxWaitSeconds = 240.0f;
	/** How long the server waits after the second swap before switching the setting on (the client's own-setting step). */
	constexpr float ClientSettingStepSeconds = 30.0f;

	int32 GPassed = 0;
	int32 GTotal = 0;
	bool GFinished = false;

	void Check(const FString& Name, const bool bPass, const FString& Detail)
	{
		++GTotal;
		GPassed += bPass ? 1 : 0;
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] CHECK %s: %s %s"), *Name, bPass ? TEXT("PASS") : TEXT("FAIL"), *Detail);
	}

	void Shot(UWorld* World, const TCHAR* Name)
	{
		if (World && World->GetNetMode() != NM_DedicatedServer)
		{
			FScreenshotRequest::RequestScreenshot(FString::Printf(TEXT("SinkingDepotShowcase_netswap_%s.png"), Name), true, false);
		}
	}

	void Then(UWorld* World, const float Delay, TFunction<void(UWorld*)> Function)
	{
		const TWeakObjectPtr<UWorld> WeakWorld(World);
		FTimerHandle Handle;
		World->GetTimerManager().SetTimer(Handle, FTimerDelegate::CreateWeakLambda(World, [WeakWorld, Function = MoveTemp(Function)]()
		{
			if (UWorld* W = WeakWorld.Get())
			{
				Function(W);
			}
		}), Delay, false);
	}

	void Finish(UWorld* World)
	{
		if (GFinished)
		{
			return;
		}
		GFinished = true;
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] RESULT %d/%d"), GPassed, GTotal);
		Then(World, 1.0f, [](UWorld* W) { Shot(W, TEXT("done")); });
	}

	UFGFactoryConnectionComponent* Connection(AActor* Actor, const EFactoryConnectionDirection Direction)
	{
		if (!Actor)
		{
			return nullptr;
		}
		TInlineComponentArray<UFGFactoryConnectionComponent*> Connections(Actor);
		for (UFGFactoryConnectionComponent* Found : Connections)
		{
			if (Found && Found->GetDirection() == Direction)
			{
				return Found;
			}
		}
		return nullptr;
	}

	FVector Ground(UWorld* World, const FVector& Location)
	{
		FHitResult Hit;
		FCollisionQueryParams Params(TEXT("SinkingDepotNetSwap"), false);
		for (TActorIterator<APawn> It(World); It; ++It)
		{
			Params.AddIgnoredActor(*It);
		}
		constexpr float Reach = 5000.0f;
		if (World->LineTraceSingleByChannel(Hit, Location + FVector(0, 0, Reach), Location - FVector(0, 0, Reach), ECC_WorldStatic, Params))
		{
			return Hit.ImpactPoint;
		}
		return Location;
	}

	AFGBuildable* SpawnAt(UWorld* World, const TCHAR* ClassPath, const FVector& Location, const float Yaw, const TSubclassOf<UFGRecipe> Recipe = nullptr)
	{
		AFGBuildableSubsystem* Buildables = AFGBuildableSubsystem::Get(World);
		UClass* Class = LoadClass<AFGBuildable>(nullptr, ClassPath);
		if (!Buildables || !Class)
		{
			return nullptr;
		}
		const FTransform Transform(FRotator(0.0f, Yaw, 0.0f), Ground(World, Location));
		AFGBuildable* Buildable = Buildables->BeginSpawnBuildable(Class, Transform);
		if (Buildable)
		{
			if (Recipe)
			{
				Buildable->SetBuiltWithRecipe(Recipe);
			}
			Buildable->FinishSpawning(Transform);
		}
		return Buildable;
	}

	UFGCircuitConnectionComponent* PowerConnector(AActor* Actor)
	{
		if (const AFGBuildablePowerPole* Pole = Cast<AFGBuildablePowerPole>(Actor))
		{
			return Pole->GetPowerConnections().Num() > 0 ? Pole->GetPowerConnections()[0] : nullptr;
		}
		return Actor ? Actor->FindComponentByClass<UFGPowerConnectionComponent>() : nullptr;
	}

	/** A power wire from A to B with its build recipe (so it has a refund), as the build gun would make it. */
	AFGBuildableWire* Wire(UWorld* World, AActor* A, AActor* B)
	{
		AFGBuildableSubsystem* Buildables = AFGBuildableSubsystem::Get(World);
		UClass* WireClass = LoadClass<AFGBuildableWire>(nullptr, SinkingDepot::PowerLineClassPath);
		UFGCircuitConnectionComponent* From = PowerConnector(A);
		UFGCircuitConnectionComponent* To = PowerConnector(B);
		if (!Buildables || !WireClass || !From || !To)
		{
			return nullptr;
		}
		const FTransform Transform(From->GetComponentLocation());
		AFGBuildableWire* NewWire = Cast<AFGBuildableWire>(Buildables->BeginSpawnBuildable(WireClass, Transform));
		if (!NewWire)
		{
			return nullptr;
		}
		NewWire->SetBuiltWithRecipe(LoadClass<UFGRecipe>(nullptr, SinkingDepot::PowerLineRecipePath));
		const bool bConnected = NewWire->Connect(From, To);
		NewWire->FinishSpawning(Transform);
		if (!bConnected)
		{
			NewWire->Destroy();
			return nullptr;
		}
		return NewWire;
	}

	/** The uploader (either kind) standing within 50 cm of Spot, ignoring one being destroyed. */
	AFGCentralStorageContainer* UploaderAt(UWorld* World, const FVector& Spot)
	{
		for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
		{
			if (IsValid(*It) && !It->IsActorBeingDestroyed() && FVector::Dist(It->GetActorLocation(), Spot) < 50.0f)
			{
				return *It;
			}
		}
		return nullptr;
	}

	const TCHAR* Kind(const AFGCentralStorageContainer* Building)
	{
		return !Building ? TEXT("nothing") : (SinkingDepot::IsSinkingDepot(Building) ? TEXT("Sinking Depot") : TEXT("normal uploader"));
	}

	FString CountUploaders(UWorld* World)
	{
		if (!World)
		{
			return TEXT("no world");
		}
		int32 Ours = 0;
		int32 Normal = 0;
		for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
		{
			if (IsValid(*It) && !It->IsActorBeingDestroyed())
			{
				++(SinkingDepot::IsSinkingDepot(*It) ? Ours : Normal);
			}
		}
		return FString::Printf(TEXT("%d Sinking Depot(s), %d normal uploader(s) in the world"), Ours, Normal);
	}

	/** Uploads up to Wanted items into the depot through a throwaway one-slot inventory (as the dev FillDepot does). */
	int32 FillDepot(UWorld* World, const TSubclassOf<UFGItemDescriptor> Item, const int32 Wanted)
	{
		AFGCentralStorageSubsystem* Depot = AFGCentralStorageSubsystem::Get(World);
		ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		if (!Depot || !Subsystem || !Item || Wanted <= 0)
		{
			return 0;
		}
		UFGInventoryComponent* Temp = NewObject<UFGInventoryComponent>(Subsystem, NAME_None, RF_Transient);
		Temp->RegisterComponent();
		Temp->Resize(1);
		int32 Uploaded = 0;
		while (Uploaded < Wanted)
		{
			if (Temp->IsIndexEmpty(0) && Temp->AddStack(FInventoryStack(FMath::Min(Wanted - Uploaded, UFGItemDescriptor::GetStackSize(Item)), Item), true) <= 0)
			{
				break;
			}
			if (!Depot->UploadItemFromInventoryToCentralStorage(Temp, 0))
			{
				break;
			}
			++Uploaded;
		}
		Temp->Empty();
		Temp->DestroyComponent();
		return Uploaded;
	}

	int32 FillDepotToLimit(UWorld* World, const TSubclassOf<UFGItemDescriptor> Item)
	{
		AFGCentralStorageSubsystem* Depot = AFGCentralStorageSubsystem::Get(World);
		return Depot ? FillDepot(World, Item, Depot->GetCentralStorageItemLimit(Item) - Depot->GetNumItemsFromCentralStorage(Item)) : 0;
	}

	// ---- Item counts (as in the regression's step 6)

	using FCounts = TMap<UClass*, int32>;

	void AddStacks(FCounts& Counts, const TArray<FInventoryStack>& Stacks)
	{
		for (const FInventoryStack& Stack : Stacks)
		{
			if (Stack.HasItems())
			{
				Counts.FindOrAdd(Stack.Item.GetItemClass()) += Stack.NumItems;
			}
		}
	}

	void AddRecipe(FCounts& Counts, UWorld* World, const TSubclassOf<UFGRecipe> Recipe, const int32 Sign = 1)
	{
		for (const FItemAmount& Amount : UFGRecipe::GetIngredients(World, Recipe))
		{
			Counts.FindOrAdd(Amount.ItemClass) += Sign * Amount.Amount;
		}
	}

	FString Describe(const FCounts& Counts)
	{
		TArray<FString> Parts;
		for (const TPair<UClass*, int32>& Pair : Counts)
		{
			if (Pair.Value != 0)
			{
				Parts.Add(FString::Printf(TEXT("%s x%d"), *GetNameSafe(Pair.Key), Pair.Value));
			}
		}
		Parts.Sort();
		return Parts.Num() ? FString::Join(Parts, TEXT(", ")) : FString(TEXT("nothing"));
	}

	FCounts CountInventory(UFGInventoryComponent* Inventory)
	{
		TArray<FInventoryStack> Stacks;
		if (Inventory)
		{
			Inventory->GetInventoryStacks(Stacks);
		}
		FCounts Counts;
		AddStacks(Counts, Stacks);
		return Counts;
	}

	/**
	 * Each of Classes summed over Player's inventory, the depot and every uploader's buffer. The build gun takes a cost
	 * from the depot first, so only this total moves by exactly the cost and the refund.
	 */
	FCounts Totals(UWorld* World, AFGCharacterPlayer* Player, const TArray<UClass*>& Classes)
	{
		const FCounts Pocket = CountInventory(Player ? Player->GetInventory() : nullptr);
		FCounts Buffers;
		for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
		{
			if (IsValid(*It) && !It->IsActorBeingDestroyed() && It->GetStorageInventory())
			{
				TArray<FInventoryStack> Stacks;
				It->GetStorageInventory()->GetInventoryStacks(Stacks);
				AddStacks(Buffers, Stacks);
			}
		}
		AFGCentralStorageSubsystem* Depot = AFGCentralStorageSubsystem::Get(World);
		FCounts Result;
		for (UClass* Class : Classes)
		{
			Result.Add(Class, Pocket.FindRef(Class) + Buffers.FindRef(Class) + (Depot ? Depot->GetNumItemsFromCentralStorage(TSubclassOf<UFGItemDescriptor>(Class)) : 0));
		}
		return Result;
	}

	TSubclassOf<UFGRecipe> OurRecipe() { return LoadClass<UFGRecipe>(nullptr, SinkingDepot::RecipeClassPath); }
	TSubclassOf<UFGRecipe> NormalRecipe() { return LoadClass<UFGRecipe>(nullptr, SinkingDepot::VanillaUploaderRecipePath); }

	bool RecipeAvailable(UWorld* World, const TSubclassOf<UFGRecipe> Recipe)
	{
		const AFGRecipeManager* Recipes = AFGRecipeManager::Get(World);
		return Recipes && Recipe && Recipes->IsRecipeAvailable(Recipe);
	}

	// ---- Server

	struct FServerState
	{
		TWeakObjectPtr<AFGCharacterPlayer> Player;
		FVector Spot = FVector::ZeroVector;
		TWeakObjectPtr<AFGBuildable> Storage;
		TWeakObjectPtr<AFGBuildablePowerPole> Pole;
		TWeakObjectPtr<AFGBuildableWire> FirstWire;
		TWeakObjectPtr<AFGCentralStorageContainer> Normal;
		FCounts WireRefund;
		TArray<UClass*> Classes;
		/** Refreshed on every poll while the old building still stands: the totals just before the client's swap. */
		FCounts Before;
		FString OldName;
		TWeakObjectPtr<AFGCentralStorageContainer> Old;
		int32 Polls = 0;
	};
	FServerState GS;

	void ServerFinishAfterClient(UWorld* World)
	{
		// The client checks the build menu after the setting goes off again; give it time before both logs end.
		Then(World, 20.0f, Finish);
	}

	/** An uploader of the given kind within 50 cm of Spot, ignoring one being destroyed (during a swap both kinds stand there). */
	AFGCentralStorageContainer* KindAt(UWorld* World, const FVector& Spot, const bool bSinkingDepot)
	{
		for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
		{
			if (IsValid(*It) && !It->IsActorBeingDestroyed() && SinkingDepot::IsSinkingDepot(*It) == bSinkingDepot
				&& FVector::Dist(It->GetActorLocation(), Spot) < 50.0f)
			{
				return *It;
			}
		}
		return nullptr;
	}

	const TCHAR* OldState()
	{
		return !GS.Old.IsValid() ? TEXT("gone") : GS.Old->IsActorBeingDestroyed() ? TEXT("being destroyed") : TEXT("still standing");
	}

	void ServerJudgeSwap(UWorld* World, const FString& Step, AFGCentralStorageContainer* Now, const int32 ExpectedLostWires, const FCounts& Delta, const bool bSettled);

	/**
	 * After the new building appeared: the game destroys the replaced one only when its dismantle effect ends
	 * (AFGBuildable::Dismantle_Implementation empties it, clears its connections and removes it from the buildable
	 * subsystem; the only AActor::Destroy on that path is in AFGBuildable::OnDismantleEffectFinished, game 520140), so it
	 * can stand for a moment. 05i judged on the first poll and saw it still standing. Wait until it is gone (up to 10 s).
	 */
	void ServerSettleSwap(UWorld* World, const FString Step, const TWeakObjectPtr<AFGCentralStorageContainer> New, const int32 ExpectedLostWires, const FCounts Delta,
		TFunction<void(UWorld*)> Next, const int32 Polls)
	{
		const bool bOldGone = !GS.Old.IsValid() || GS.Old->IsActorBeingDestroyed();
		if (!bOldGone && Polls < 20)
		{
			Then(World, PollSeconds, [Step, New, ExpectedLostWires, Delta, Next, Polls](UWorld* W) { ServerSettleSwap(W, Step, New, ExpectedLostWires, Delta, Next, Polls + 1); });
			return;
		}
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: swap %s settled after %.1f s more: old one %s"), *Step, Polls * PollSeconds, OldState());
		ServerJudgeSwap(World, Step, New.Get(), ExpectedLostWires, Delta, bOldGone);
		GS.Old.Reset();
		GS.OldName.Reset();
		Then(World, 1.0f, Next);
	}

	/**
	 * Waits for the client's swap at GS.Spot (old kind -> new kind), lets it settle, then runs the shared swap checks.
	 * Delta: how much player + depot + buffers must change by. ExpectedLostWires: wires the game can't re-attach (a
	 * normal uploader has no power connection).
	 */
	void ServerWatchSwap(UWorld* World, const FString Step, const bool bToSinkingDepot, const int32 ExpectedLostWires, const FCounts Delta, TFunction<void(UWorld*)> Next)
	{
		AFGCentralStorageContainer* New = KindAt(World, GS.Spot, bToSinkingDepot);
		if (!New)
		{
			// Not swapped yet (a swap spawns the new building, charges and refunds in one server frame; polls run between
			// frames): the totals just before it, and the building it will replace.
			if (AFGCentralStorageContainer* Old = KindAt(World, GS.Spot, !bToSinkingDepot))
			{
				GS.Before = Totals(World, GS.Player.Get(), GS.Classes);
				GS.OldName = Old->GetName();
				GS.Old = Old;
			}
			if (++GS.Polls * PollSeconds > MaxWaitSeconds)
			{
				AFGCentralStorageContainer* Now = UploaderAt(World, GS.Spot);
				Check(FString::Printf(TEXT("S%s the client's swap arrived"), *Step), false,
					FString::Printf(TEXT("no swap within %.0f s; on the spot: %s (%s); %s"), MaxWaitSeconds, *GetNameSafe(Now), Kind(Now), *CountUploaders(World)));
				Finish(World);
				return;
			}
			Then(World, PollSeconds, [Step, bToSinkingDepot, ExpectedLostWires, Delta, Next](UWorld* W) { ServerWatchSwap(W, Step, bToSinkingDepot, ExpectedLostWires, Delta, Next); });
			return;
		}
		GS.Polls = 0;
		if (GS.OldName.IsEmpty())
		{
			Check(FString::Printf(TEXT("S%s the old building was seen before the swap"), *Step), false,
				FString::Printf(TEXT("the new %s was already there on the first poll; nothing to compare with"), *New->GetName()));
			Finish(World);
			return;
		}
		// Information only: the state on the first poll after the swap.
		const UFGFactoryConnectionComponent* NewIn = Connection(New, EFactoryConnectionDirection::FCD_INPUT);
		const TCHAR* BeltNow = NewIn && NewIn->IsConnected() ? TEXT("connected") : TEXT("free");
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: swap %s seen: %s -> %s; right now the old one is %s, new input %s; %s"), *Step, *GS.OldName, *New->GetName(), OldState(),
			BeltNow, *CountUploaders(World));
		ServerSettleSwap(World, Step, New, ExpectedLostWires, Delta, Next, 0);
	}

	/** The shared swap checks, once the replaced building is gone (bSettled false: it still stood after 10 s). */
	void ServerJudgeSwap(UWorld* World, const FString& Step, AFGCentralStorageContainer* Now, const int32 ExpectedLostWires, const FCounts& Delta, const bool bSettled)
	{
		Check(FString::Printf(TEXT("S%s replaced in place on the server"), *Step), bSettled && Now && !Now->IsActorBeingDestroyed() && UploaderAt(World, GS.Spot) == Now,
			FString::Printf(TEXT("%s -> %s (%s), old one %s; %s"), *GS.OldName, *GetNameSafe(Now), Kind(Now), OldState(), *CountUploaders(World)));
		if (!Now)
		{
			return;
		}
		const SinkingDepot::Convert::FSwapResult& Swap = SinkingDepot::Convert::LastSwap();
		Check(FString::Printf(TEXT("S%s buffer moved"), *Step), Swap.Old == GS.OldName && Swap.Moved > 0 && Swap.Left == 0,
			FString::Printf(TEXT("last swap %s -> %s, %lld moved, %lld left (expected old %s)"), *Swap.Old, *Swap.New, Swap.Moved, Swap.Left, *GS.OldName));
		Check(FString::Printf(TEXT("S%s removed wires refunded"), *Step), Swap.Old == GS.OldName && Swap.LostWires == ExpectedLostWires
			&& Swap.WireRefundAdded == Swap.WireRefundTotal && (ExpectedLostWires == 0 || Swap.WireRefundTotal > 0),
			FString::Printf(TEXT("%d wire(s) removed (expected %d), %lld of %lld refund item(s) returned"), Swap.LostWires, ExpectedLostWires, Swap.WireRefundAdded, Swap.WireRefundTotal));
		const UFGFactoryConnectionComponent* In = Connection(Now, EFactoryConnectionDirection::FCD_INPUT);
		const UFGFactoryConnectionComponent* Out = Connection(GS.Storage.Get(), EFactoryConnectionDirection::FCD_OUTPUT);
		Check(FString::Printf(TEXT("S%s belt kept"), *Step), In && Out && In->GetConnection() == Out,
			FString::Printf(TEXT("input connected to %s"), In && In->GetConnection() ? *GetNameSafe(In->GetConnection()->GetOwner()) : TEXT("nothing")));
		const FCounts After = Totals(World, GS.Player.Get(), GS.Classes);
		FCounts Change;
		for (UClass* Class : GS.Classes)
		{
			Change.Add(Class, After.FindRef(Class) - GS.Before.FindRef(Class));
		}
		Check(FString::Printf(TEXT("S%s cost and refund"), *Step), Describe(Change) == Describe(Delta),
			FString::Printf(TEXT("client + depot + buffers changed by %s; expected %s"), *Describe(Change), *Describe(Delta)));
	}

	void ServerSettingOff(UWorld* World)
	{
		FString Message;
		ASinkingDepotSubsystem::SetBoolSetting(World, SinkingDepot::KeyVanillaUploadersSink, false, Message);
		const ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		Check(TEXT("S6 setting off again: back in the build menu"), RecipeAvailable(World, OurRecipe()) && Subsystem && !Subsystem->AreVanillaUploadersSinking(),
			FString::Printf(TEXT("recipe available %d (%s)"), RecipeAvailable(World, OurRecipe()), *Message));
		ServerFinishAfterClient(World);
	}

	void ServerSwapWhileHidden(UWorld* World)
	{
		FCounts Delta;
		AddRecipe(Delta, World, OurRecipe());
		AddRecipe(Delta, World, NormalRecipe(), -1);
		ServerWatchSwap(World, TEXT("5 to normal while hidden"), false, 0, Delta, ServerSettingOff);
	}

	int32 CouponsOf(UWorld* World, const AFGCharacterPlayer* Player)
	{
		const AFGResourceSinkSubsystem* Sink = AFGResourceSinkSubsystem::Get(World);
		const TSubclassOf<UFGItemDescriptor> Coupon = Sink ? Sink->GetCouponClass() : TSubclassOf<UFGItemDescriptor>();
		return (Player && Player->GetInventory() && Coupon) ? Player->GetInventory()->GetNumItems(Coupon) : -1;
	}

	void ServerWatchPrint(UWorld* World)
	{
		const AFGResourceSinkSubsystem* Sink = AFGResourceSinkSubsystem::Get(World);
		if (CouponsOf(World, GS.Player.Get()) <= 0)
		{
			if (++GS.Polls * PollSeconds > MaxWaitSeconds)
			{
				Check(TEXT("S4 the client's print reached its inventory, counted once"), false,
					FString::Printf(TEXT("nothing printed within %.0f s; still available %d"), MaxWaitSeconds, Sink ? Sink->GetNumCoupons() : -1));
				Finish(World);
				return;
			}
			Then(World, PollSeconds, ServerWatchPrint);
			return;
		}
		GS.Polls = 0;
		// Again 10 s later, in case anything arrives twice. The client's next swap is watched meanwhile below.
		Then(World, 10.0f, [](UWorld* W)
		{
			const AFGResourceSinkSubsystem* Sink2 = AFGResourceSinkSubsystem::Get(W);
			const int32 Now = CouponsOf(W, GS.Player.Get());
			const int32 Left = Sink2 ? Sink2->GetNumCoupons() : -1;
			Check(TEXT("S4 the client's print reached its inventory, counted once"), Now == CouponsGiven && Left == 0,
				FString::Printf(TEXT("client inventory %d, still available %d (given %d)"), Now, Left, CouponsGiven));
		});
		ServerSwapWhileHidden(World);
	}

	void ServerSettingOn(UWorld* World)
	{
		SinkingDepot::Overflow::FRuntime& R = SinkingDepot::Overflow::Runtime();
		const ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		// The client changed its own Mod Options value during the wait; settings are the server's.
		Check(TEXT("S3 the client's own setting changed nothing here"), !R.bVanillaUploadersSink.load() && Subsystem && !Subsystem->AreVanillaUploadersSinking()
			&& RecipeAvailable(World, OurRecipe()),
			FString::Printf(TEXT("setting %d, replicated %d, recipe available %d"), R.bVanillaUploadersSink.load(), Subsystem && Subsystem->AreVanillaUploadersSinking(),
				RecipeAvailable(World, OurRecipe())));
		FString Message;
		ASinkingDepotSubsystem::SetBoolSetting(World, SinkingDepot::KeyVanillaUploadersSink, true, Message);
		Check(TEXT("S3 setting on: hidden from the build menu"), R.bVanillaUploadersSink.load() && Subsystem && Subsystem->AreVanillaUploadersSinking()
			&& !RecipeAvailable(World, OurRecipe()) && RecipeAvailable(World, NormalRecipe()),
			FString::Printf(TEXT("replicated %d, Sinking Depot recipe available %d, normal %d (%s)"), Subsystem && Subsystem->AreVanillaUploadersSinking(),
				RecipeAvailable(World, OurRecipe()), RecipeAvailable(World, NormalRecipe()), *Message));
		// The normal uploader sinks what the full depot can't take.
		AFGCentralStorageContainer* Normal = GS.Normal.Get();
		const TSubclassOf<UFGItemDescriptor> Plate(LoadClass<UFGItemDescriptor>(nullptr, IronPlatePath));
		FillDepotToLimit(World, Plate);
		const int64 SunkBefore = R.SunkDepotFull.load();
		const int32 Added = Normal ? Normal->GetStorageInventory()->AddStack(FInventoryStack(PlatesForNormal, Plate), true) : 0;
		Then(World, 4.0f, [Plate, Added, SunkBefore](UWorld* W)
		{
			AFGCentralStorageContainer* N = GS.Normal.Get();
			const int64 Sunk = SinkingDepot::Overflow::Runtime().SunkDepotFull.load() - SunkBefore;
			const int32 Left = N ? N->GetStorageInventory()->GetNumItems(Plate) : -1;
			Check(TEXT("S3 the normal uploader sinks with the setting on"), Added == PlatesForNormal && Sunk == Added && Left == 0,
				FString::Printf(TEXT("sunk %lld of %d, %d left"), Sunk, Added, Left));
			GS.Polls = 0;
			ServerWatchPrint(W);
		});
	}

	void ServerSwapBack(UWorld* World)
	{
		FCounts Delta;
		AddRecipe(Delta, World, NormalRecipe());
		AddRecipe(Delta, World, OurRecipe(), -1);
		ServerWatchSwap(World, TEXT("2 to Sinking Depot"), true, 0, Delta, [](UWorld* W)
		{
			UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: switching %s on in %.0f s (the client checks its own setting meanwhile)"),
				SinkingDepot::KeyVanillaUploadersSink, ClientSettingStepSeconds);
			Then(W, ClientSettingStepSeconds, ServerSettingOn);
		});
	}

	void ServerSetup(UWorld* World)
	{
		AFGCharacterPlayer* Player = GS.Player.Get();
		APlayerController* Controller = Player ? Cast<APlayerController>(Player->GetController()) : nullptr;
		ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		AFGSchematicManager* Schematics = AFGSchematicManager::Get(World);
		AFGResourceSinkSubsystem* Sink = AFGResourceSinkSubsystem::Get(World);
		AFGGameState* State = World->GetGameState<AFGGameState>();
		const TSubclassOf<UFGRecipe> Ours = OurRecipe();
		const TSubclassOf<UFGRecipe> Normal = NormalRecipe();
		const TSubclassOf<UFGItemDescriptor> Mercer(LoadClass<UFGItemDescriptor>(nullptr, MercerSpherePath));
		if (!Player || !Controller || !Subsystem || !Schematics || !Sink || !State || !Ours || !Normal || !Mercer)
		{
			Check(TEXT("S0 setup"), false, FString::Printf(TEXT("client player %d, controller %d, subsystem %d, schematics %d, sink %d, game state %d, classes %d"),
				Player != nullptr, Controller != nullptr, Subsystem != nullptr, Schematics != nullptr, Sink != nullptr, State != nullptr, Ours && Normal && Mercer));
			Finish(World);
			return;
		}
		// The build gun is gated during onboarding; finish it like the game's own skip does.
		if (AFGTutorialIntroManager* Tutorial = AFGTutorialIntroManager::Get(World); Tutorial && !Tutorial->GetIsTutorialCompleted())
		{
			Tutorial->SkipOnboarding();
		}
		Schematics->GiveAccessToSchematic(Subsystem->GetDepotResearch(), nullptr, ESchematicUnlockFlags::BlockTelemetry);
		Subsystem->GrantIfResearched(TEXT("netswap"));
		FString Message;
		ASinkingDepotSubsystem::SetBoolSetting(World, SinkingDepot::KeyVanillaUploadersSink, false, Message);
		State->SetCheatNoCost(false);

		// Layout: A (the Sinking Depot under test) 26 m ahead of the client, fed straight from a storage container 7 m out on
		// its input side (behind A as the client sees it), wired to a pole beside it. The client stands 11 m from A on the
		// side away from the input, facing it.
		// N (the normal uploader for the coupon tab) 10 m to the client's side, well off the line of aim.
		const float Yaw = Player->GetActorRotation().Yaw;
		const FVector Forward = FRotator(0.0f, Yaw, 0.0f).Vector();
		AFGCentralStorageContainer* A = Cast<AFGCentralStorageContainer>(SpawnAt(World, SinkingDepot::BuildClassPath, Player->GetActorLocation() + Forward * 2600.0f, Yaw + 180.0f, Ours));
		UFGFactoryConnectionComponent* In = Connection(A, EFactoryConnectionDirection::FCD_INPUT);
		if (!A || !In)
		{
			Check(TEXT("S0 setup"), false, FString::Printf(TEXT("Sinking Depot %s, input %d"), *GetNameSafe(A), In != nullptr));
			Finish(World);
			return;
		}
		const FVector Centre = A->GetComponentsBoundingBox(true).GetCenter();
		FVector Out = In->GetComponentLocation() - Centre;
		Out.Z = 0.0f;
		Out = Out.GetSafeNormal();
		const FVector Side = FVector::CrossProduct(Out, FVector::UpVector);
		// The game's upgrade moves a connection to the new building only when the partner faces the new port: in
		// AFGBuildableHologram::ConfigureComponents (game 520140, from 0x180A78DF0) the dot product of the two connectors'
		// forward vectors must be <= -0.9 (constant 0xbf666666), then the closest compatible free port wins. A real belt or
		// snapped attachment always faces the port; a SetConnection between two unrelated ports may not (05i: "new input
		// free" on all three swaps). So the storage container's output must face A's input. Its output points sideways
		// relative to the container (05j: dot 0.03 at yaw 53, -0.03 at 233), so measure it on a probe instead of guessing
		// turns: yaw and offset of the output relative to the actor, then spawn the container so that its output sits 7 m
		// in front of A's input and points at it. (No distance limit in ConfigureComponents, and A has one input.)
		// Not closer: in 05k the output sat 2 m out (3.7 m measured), and the client's swap click, though it targeted A,
		// never reached the server; with the container 7 m out (05i/05j) every swap went through. The container is on the
		// input side, behind A as the client sees it (Stand is on the other side), so it can't block the aim (05k: the
		// gun's hit was A every time); a clearance overlap with the swap hologram is the likely cause.
		const FVector InForward = FVector(In->GetForwardVector().X, In->GetForwardVector().Y, 0.0f).GetSafeNormal();
		double StorageYaw = Out.Rotation().Yaw;
		FVector OutputLocal = FVector::ZeroVector;
		if (AFGBuildable* Probe = SpawnAt(World, StorageContainerPath, In->GetComponentLocation() + Out * 2000.0f, StorageYaw))
		{
			if (const UFGFactoryConnectionComponent* ProbeOut = Connection(Probe, EFactoryConnectionDirection::FCD_OUTPUT))
			{
				StorageYaw += (-InForward).Rotation().Yaw - ProbeOut->GetForwardVector().Rotation().Yaw;
				OutputLocal = Probe->GetActorQuat().UnrotateVector(ProbeOut->GetComponentLocation() - Probe->GetActorLocation());
			}
			Probe->Destroy();
		}
		// Out (A's centre -> its input) is outward for sure; the input's own forward is only used for the facing.
		const FVector OutputAt = In->GetComponentLocation() + Out * 700.0f;
		AFGBuildable* Storage = SpawnAt(World, StorageContainerPath, OutputAt - FRotator(0.0f, StorageYaw, 0.0f).RotateVector(OutputLocal), StorageYaw);
		UFGFactoryConnectionComponent* StorageOut = Connection(Storage, EFactoryConnectionDirection::FCD_OUTPUT);
		const float Facing = StorageOut ? FVector::DotProduct(StorageOut->GetForwardVector(), In->GetForwardVector()) : 1.0f;
		const FVector OutputOffset = StorageOut ? StorageOut->GetComponentLocation() - In->GetComponentLocation() : FVector::ZeroVector;
		const FVector StorageOffset = Storage ? Storage->GetActorLocation() - A->GetActorLocation() : FVector::ZeroVector;
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: storage container at yaw %.0f: output faces A's input with dot %.2f (the upgrade needs <= -0.9), %.1f m out from it (%.1f m along A's outward, %.1f m up); container origin %.1f m from A's, %.1f m along outward (the client stands at about -11 m), %.1f m up; A's input forward . outward %.2f"),
			StorageYaw, Facing, OutputOffset.Size2D() / 100.0f, FVector::DotProduct(OutputOffset, Out) / 100.0f, OutputOffset.Z / 100.0f,
			StorageOffset.Size2D() / 100.0f, FVector::DotProduct(StorageOffset, Out) / 100.0f, StorageOffset.Z / 100.0f, FVector::DotProduct(InForward, Out));
		if (StorageOut)
		{
			StorageOut->SetConnection(In);
		}
		AFGBuildablePowerPole* Pole = Cast<AFGBuildablePowerPole>(SpawnAt(World, PowerPolePath, Centre + Side * 900.0f, Yaw));
		AFGBuildableWire* FirstWire = Wire(World, Pole, A);
		const FVector Stand = Ground(World, Centre - Out * 1100.0f) + FVector(0.0f, 0.0f, 180.0f);
		AFGCentralStorageContainer* N = Cast<AFGCentralStorageContainer>(SpawnAt(World, SinkingDepot::VanillaUploaderClassPath, Stand - Side * 1000.0f, Out.Rotation().Yaw, Normal));

		// The depot is full of Mercer Spheres (which the AWESOME Sink won't take), so A keeps 20 in its buffer.
		FillDepotToLimit(World, Mercer);
		const int32 InBuffer = A->GetStorageInventory()->AddStack(FInventoryStack(MercerInBuffer, Mercer), true);

		TArray<FInventoryStack> RefundStacks;
		if (FirstWire)
		{
			IFGDismantleInterface::Execute_GetDismantleRefund(FirstWire, RefundStacks, false);
		}
		GS.WireRefund.Reset();
		AddStacks(GS.WireRefund, RefundStacks);
		FCounts Involved = GS.WireRefund;
		AddRecipe(Involved, World, Ours);
		AddRecipe(Involved, World, Normal);
		Involved.FindOrAdd(Mercer.Get());
		GS.Classes.Reset();
		Involved.GetKeys(GS.Classes);

		// Real costs; the client holds exactly a normal uploader's cost. Its swaps then pay their way (each refund covers the next).
		UFGInventoryComponent* Pocket = Player->GetInventory();
		Pocket->Empty();
		for (const FItemAmount& Amount : UFGRecipe::GetIngredients(World, Normal))
		{
			Pocket->AddStack(FInventoryStack(Amount.Amount, Amount.ItemClass), true);
		}
		Sink->AddResourceSinkCoupons(CouponsGiven - Sink->GetNumCoupons(), false);
		Player->TeleportTo(Stand, Out.Rotation());
		Controller->ClientSetRotation(Out.Rotation());

		GS.Spot = A->GetActorLocation();
		GS.Storage = Storage;
		GS.Pole = Pole;
		GS.FirstWire = FirstWire;
		GS.Normal = N;
		GS.Polls = 0;
		Check(TEXT("S0 storage output faces A's input"), Facing <= -0.9f, FString::Printf(TEXT("dot %.2f (the game's upgrade re-attaches a partner only at <= -0.9)"), Facing));
		Check(TEXT("S0 setup"), N && Storage && StorageOut && In->GetConnection() == StorageOut && Pole && FirstWire && GS.WireRefund.Num() > 0 && InBuffer == MercerInBuffer
			&& RecipeAvailable(World, Ours) && RecipeAvailable(World, Normal) && !SinkingDepot::Overflow::Runtime().bVanillaUploadersSink.load()
			&& Sink->GetNumCoupons() == CouponsGiven && ASinkingDepotSwapHologram::IsInstalled(),
			FString::Printf(TEXT("for %s: A %s (%d Mercer Spheres, fed by %s, wire %s refunding %s), N %s, both recipes %d/%d, setting off (%s), coupons %d, swap hologram %d, client holds %s"),
				*GetNameSafe(Player), *GetNameSafe(A), InBuffer, *GetNameSafe(Storage), *GetNameSafe(FirstWire), *Describe(GS.WireRefund), *GetNameSafe(N),
				RecipeAvailable(World, Ours), RecipeAvailable(World, Normal), *Message, Sink->GetNumCoupons(), ASinkingDepotSwapHologram::IsInstalled(), *Describe(CountInventory(Pocket))));

		// Step 1: the client swaps A to a normal uploader (after a look without the modifier, which must not swap).
		FCounts Delta = GS.WireRefund;
		AddRecipe(Delta, World, Ours);
		AddRecipe(Delta, World, Normal, -1);
		ServerWatchSwap(World, TEXT("1 to normal"), false, 1, Delta, [](UWorld* W)
		{
			Check(TEXT("S1 wire removed, pole kept"), !GS.FirstWire.IsValid() && GS.Pole.IsValid(),
				FString::Printf(TEXT("wire still there %d, pole still there %d"), GS.FirstWire.IsValid(), GS.Pole.IsValid()));
			ServerSwapBack(W);
		});
	}

	/**
	 * Whether the game still waits for this client's initial net load: the controller is in AFGGameState's private
	 * mPendingReplyNetLoadStatusMap (read by reflection) from the first load status update the server sends it
	 * (OnInitialNetLoadStatusUpdate, FindOrAdd) until the client reports the load complete
	 * (UFGGameStateRemoteCallObject::Server_InitialNetLoadComplete_Implementation removes it and logs "Net Load Initial
	 * Complete"; game 520140). -1: the map wasn't found.
	 */
	int32 InitialLoadPending(UWorld* World, APlayerController* Controller)
	{
		static const FMapProperty* Property = FindFProperty<FMapProperty>(AFGGameState::StaticClass(), TEXT("mPendingReplyNetLoadStatusMap"));
		const AFGGameState* State = World->GetGameState<AFGGameState>();
		if (!Property || !State)
		{
			return -1;
		}
		const TMap<TObjectPtr<APlayerController>, bool>* Pending = Property->ContainerPtrToValuePtr<TMap<TObjectPtr<APlayerController>, bool>>(State);
		return Pending->Contains(Controller) ? 1 : 0;
	}

	/**
	 * Sets up once the client has finished its initial net load and at least 15 s after it joined. A fixed 15 s was not
	 * enough on the Linux dedicated server (chain 06y): the client froze for 22 s while loading ("Took too long to receive
	 * packets"), the setup ran during that freeze, 16 s before the server logged the client's initial load complete, and
	 * the client never saw the items the setup put in its inventory (everything else arrived). Polls every 0.5 s. Load
	 * never seen pending within 15 s (a quick join, done between polls): set up as before. Still pending after 10 min: FAIL.
	 */
	void ServerWaitForLoad(UWorld* World, const TWeakObjectPtr<APlayerController> Controller, const double Joined, const bool bSeenPending, const double DoneAt)
	{
		APlayerController* C = Controller.Get();
		if (!C || !GS.Player.IsValid())
		{
			Check(TEXT("S0 a client joined"), false, TEXT("the client left before the setup"));
			Finish(World);
			return;
		}
		const double Now = World->GetTimeSeconds();
		const int32 Pending = InitialLoadPending(World, C);
		const bool bSeen = bSeenPending || Pending == 1;
		double Done = DoneAt;
		if (Pending != 1 && Done < 0.0 && (bSeen || Pending < 0 || Now - Joined >= 15.0))
		{
			Done = Now;
			UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: %s's initial net load: %s, %.1f s after it joined"), *GetNameSafe(C),
				Pending < 0 ? TEXT("map not found, not gated") : bSeen ? TEXT("complete") : TEXT("never seen pending (a quick join)"), Now - Joined);
		}
		if (Done >= 0.0 && Now - Joined >= 15.0 && Now - Done >= 5.0)
		{
			ServerSetup(World);
			return;
		}
		if (Pending == 1 && Now - Joined >= 600.0)
		{
			Check(TEXT("S0 the client's initial net load completed"), false, FString::Printf(TEXT("%s still pending %.0f s after it joined"), *GetNameSafe(C), Now - Joined));
			Finish(World);
			return;
		}
		Then(World, 0.5f, [Controller, Joined, bSeen, Done](UWorld* W) { ServerWaitForLoad(W, Controller, Joined, bSeen, Done); });
	}

	void ServerWaitForClient(UWorld* World, const int32 Polls)
	{
		for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
		{
			APlayerController* Controller = It->Get();
			if (Controller && !Controller->IsLocalController() && Cast<AFGCharacterPlayer>(Controller->GetPawn()))
			{
				GS.Player = Cast<AFGCharacterPlayer>(Controller->GetPawn());
				UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] server: %s joined; setting up once its initial net load is complete (5 s after) and at least 15 s from now"),
					*GetNameSafe(GS.Player.Get()));
				ServerWaitForLoad(World, Controller, World->GetTimeSeconds(), false, -1.0);
				return;
			}
		}
		if (Polls < 300)
		{
			Then(World, 3.0f, [Polls](UWorld* W) { ServerWaitForClient(W, Polls + 1); });
			return;
		}
		Check(TEXT("S0 a client joined"), false, TEXT("none within 15 min"));
		Finish(World);
	}

	// ---- Client

	struct FClientState
	{
		TWeakObjectPtr<AFGCentralStorageContainer> Normal;
		FVector Spot = FVector::ZeroVector;
		bool bOwnSettingBefore = false;
	};
	FClientState GC;

	AFGCharacterPlayer* LocalPlayer(UWorld* World, APlayerController*& OutController)
	{
		OutController = World ? World->GetFirstPlayerController() : nullptr;
		return OutController ? Cast<AFGCharacterPlayer>(OutController->GetPawn()) : nullptr;
	}

	UFGBuildGunStateBuild* BuildState(UWorld* World)
	{
		APlayerController* C = nullptr;
		AFGCharacterPlayer* P = LocalPlayer(World, C);
		AFGBuildGun* Gun = P ? P->GetBuildGun() : nullptr;
		return Gun ? Cast<UFGBuildGunStateBuild>(Gun->GetCurrentState()) : nullptr;
	}

	void LogGun(UWorld* World, const FString& Step)
	{
		APlayerController* C = nullptr;
		AFGCharacterPlayer* P = LocalPlayer(World, C);
		AFGBuildGun* Gun = P ? P->GetBuildGun() : nullptr;
		UFGBuildGunStateBuild* State = BuildState(World);
		AFGHologram* Hologram = State ? State->GetHologram() : nullptr;
		// Why a click would do nothing: the hologram's own verdict and each disqualifier (class and the game's text, which
		// may show as a string table key in these builds).
		FString Disqualifiers = TEXT("-");
		if (Hologram)
		{
			TArray<TSubclassOf<UFGConstructDisqualifier>> Found;
			Hologram->GetConstructDisqualifiers(Found);
			Disqualifiers = Found.Num() == 0 ? FString(TEXT("none")) : FString();
			for (const TSubclassOf<UFGConstructDisqualifier>& Each : Found)
			{
				Disqualifiers += FString::Printf(TEXT("%s%s%s '%s'"), Disqualifiers.IsEmpty() ? TEXT("") : TEXT("; "), *GetNameSafe(Each.Get()),
					UFGConstructDisqualifier::GetIsSoftDisqualifier(Each) ? TEXT(" (soft)") : TEXT(""), *UFGConstructDisqualifier::GetDisqualifyingText(Each).ToString());
			}
		}
		const FHitResult Hit = Gun ? Gun->GetHitResult() : FHitResult();
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] client %s: gun equipped %d, state %s, hologram %s at %s, aiming at %s (hit at %s, %.1f m), upgrade target %s, can construct %d, disqualifiers: %s"),
			*Step, P && P->IsBuildGunEquipped(), *GetNameSafe(Gun ? Gun->GetCurrentState() : nullptr), *GetNameSafe(Hologram),
			Hologram ? *Hologram->GetActorLocation().ToCompactString() : TEXT("-"), *GetNameSafe(Hit.GetActor()), *Hit.ImpactPoint.ToCompactString(),
			P ? FVector::Dist(P->GetActorLocation(), Hit.ImpactPoint) / 100.0f : -1.0f,
			Hologram ? *GetNameSafe(Hologram->GetUpgradedActor()) : TEXT("-"), Hologram && Hologram->CanConstruct(), *Disqualifiers);
	}

	/** What one ClientSwap saw: at the click (hologram, its upgrade target, the spot's kind) and on the spot 4 s later. */
	struct FSwapFacts
	{
		bool bOurs = false;
		bool bTargeted = false;
		bool bWasSinkingDepot = false;
		FString Hologram;
		FString UpgradeTarget;
		AFGCentralStorageContainer* Now = nullptr;
	};

	bool GunEquipped(UWorld* World)
	{
		APlayerController* C = nullptr;
		const AFGCharacterPlayer* P = LocalPlayer(World, C);
		return P && P->IsBuildGunEquipped();
	}

	/**
	 * Waits until the build gun is (bWant) equipped and still is 0.5 s later. On a client ToggleBuildGun doesn't take effect
	 * at once: right after an unequip IsBuildGunEquipped() still says 1 (seen in the 0.3.4 hosted run, where the next step
	 * then skipped equipping and clicked with no gun). Next gets false after 10 s without a settled state.
	 */
	void WaitForGun(UWorld* World, const bool bWant, const int32 Polls, TFunction<void(UWorld*, bool)> Next)
	{
		if (GunEquipped(World) == bWant)
		{
			Then(World, 0.5f, [bWant, Polls, Next](UWorld* W)
			{
				if (GunEquipped(W) == bWant)
				{
					Next(W, true);
				}
				else
				{
					WaitForGun(W, bWant, Polls + 3, Next);
				}
			});
			return;
		}
		if (Polls >= 40)
		{
			Next(World, false);
			return;
		}
		Then(World, 0.25f, [bWant, Polls, Next](UWorld* W) { WaitForGun(W, bWant, Polls + 1, Next); });
	}

	/**
	 * The client's real build gun, holding Recipe, aimed at the building on GC.Spot from where the server put the player.
	 * The modifier goes through the build state's own handler for the snap key (ChangeGuidelineSnapMode, which also tells
	 * the server). bClick clicks once. OnDone gets what the gun showed just before the click and what stands on the spot
	 * 4 s later (replicated), after the gun is put away again.
	 */
	void ClientSwap(UWorld* World, const TSubclassOf<UFGRecipe> Recipe, const FString Step, const bool bModifier, const bool bClick,
		TFunction<void(UWorld*, const FSwapFacts&)> OnDone)
	{
		AFGCentralStorageContainer* Target = UploaderAt(World, GC.Spot);
		if (!Target)
		{
			Check(FString::Printf(TEXT("C%s target present"), *Step), false, TEXT("nothing on the spot"));
			OnDone(World, FSwapFacts());
			return;
		}
		const FVector Centre = Target->GetComponentsBoundingBox(true).GetCenter();
		const TWeakObjectPtr<AFGCentralStorageContainer> WeakTarget(Target);
		APlayerController* C0 = nullptr;
		if (AFGCharacterPlayer* P = LocalPlayer(World, C0); P && P->GetBuildGun() && !P->IsBuildGunEquipped())
		{
			P->ToggleBuildGun();
		}
		WaitForGun(World, true, 0, [Recipe, Step, Centre, WeakTarget, bModifier, bClick, OnDone](UWorld* W0, const bool bEquipped)
		{
			if (!bEquipped)
			{
				Check(FString::Printf(TEXT("C%s build gun equipped"), *Step), false, TEXT("not equipped (or not settled) 10 s after ToggleBuildGun"));
				FSwapFacts Facts;
				Facts.Now = UploaderAt(W0, GC.Spot);
				Facts.bWasSinkingDepot = Facts.Now && SinkingDepot::IsSinkingDepot(Facts.Now);
				OnDone(W0, Facts);
				return;
			}
			{
				APlayerController* C = nullptr;
				if (AFGCharacterPlayer* P = LocalPlayer(W0, C); P && P->GetBuildGun())
				{
					P->GetBuildGun()->GotoBuildState(Recipe);
				}
			}
			// Aim and set the modifier; again just before looking, in case the hologram was replaced meanwhile.
			const auto AimAndModifier = [Centre, bModifier](UWorld* W)
			{
				APlayerController* C = nullptr;
				LocalPlayer(W, C);
				if (C)
				{
					const FVector Eye = C->PlayerCameraManager ? C->PlayerCameraManager->GetCameraLocation() : C->GetPawn()->GetActorLocation();
					C->SetControlRotation((Centre - Eye).Rotation());
				}
				if (UFGBuildGunStateBuild* State = BuildState(W))
				{
					// What the key's handler does (it also tells the server). It returns early when the mode is unchanged, so a
					// hologram spawned since the first call gets the flag directly too, as the handler would have given it.
					State->ChangeGuidelineSnapMode(bModifier);
					if (AFGHologram* Hologram = State->GetHologram())
					{
						Hologram->SetSnapToGuideLines(bModifier);
					}
				}
			};
			Then(W0, 2.5f, AimAndModifier);
			Then(W0, 3.5f, AimAndModifier);
			Then(W0, 4.0f, [Step, WeakTarget, bClick, OnDone](UWorld* W)
			{
				UFGBuildGunStateBuild* State = BuildState(W);
				AFGHologram* Hologram = State ? State->GetHologram() : nullptr;
				FSwapFacts Facts;
				Facts.bOurs = Hologram && Hologram->IsA<ASinkingDepotSwapHologram>();
				Facts.bTargeted = Hologram && WeakTarget.IsValid() && Hologram->GetUpgradedActor() == WeakTarget.Get();
				Facts.bWasSinkingDepot = WeakTarget.IsValid() && SinkingDepot::IsSinkingDepot(WeakTarget.Get());
				Facts.Hologram = Hologram ? Hologram->GetClass()->GetName() : TEXT("none");
				Facts.UpgradeTarget = Hologram ? GetNameSafe(Hologram->GetUpgradedActor()) : TEXT("-");
				LogGun(W, Step + TEXT(", before the click"));
				APlayerController* C = nullptr;
				AFGCharacterPlayer* P = LocalPlayer(W, C);
				if (bClick && P && P->GetBuildGun())
				{
					P->GetBuildGun()->OnPrimaryFirePressed();
					Then(W, 0.15f, [](UWorld* W2)
					{
						APlayerController* C2 = nullptr;
						if (AFGCharacterPlayer* P2 = LocalPlayer(W2, C2); P2 && P2->GetBuildGun())
						{
							P2->GetBuildGun()->OnPrimaryFireReleased();
						}
					});
				}
				Then(W, 4.0f, [Step, Facts, OnDone](UWorld* W2)
				{
					if (UFGBuildGunStateBuild* State2 = BuildState(W2))
					{
						State2->ChangeGuidelineSnapMode(false); // the key goes up
					}
					APlayerController* C2 = nullptr;
					if (AFGCharacterPlayer* P2 = LocalPlayer(W2, C2); P2 && P2->IsBuildGunEquipped())
					{
						P2->ToggleBuildGun();
					}
					// The next step starts from a settled, put-away gun.
					WaitForGun(W2, false, 0, [Step, Facts, OnDone](UWorld* W3, const bool bPutAway)
					{
						if (!bPutAway)
						{
							Check(FString::Printf(TEXT("C%s build gun put away"), *Step), false, TEXT("still equipped (or not settled) 10 s after ToggleBuildGun"));
						}
						FSwapFacts Done = Facts;
						Done.Now = UploaderAt(W3, GC.Spot);
						UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] client %s: now on the spot: %s (%s)"), *Step, *GetNameSafe(Done.Now), Kind(Done.Now));
						OnDone(W3, Done);
					});
				});
			});
		});
	}

	void ClientCheckSwap(const FString& Step, const FSwapFacts& Facts, const bool bWantSinkingDepot)
	{
		Check(FString::Printf(TEXT("C%s: targeted with the modifier"), *Step), Facts.bTargeted,
			FString::Printf(TEXT("hologram %s, its upgrade target %s"), *Facts.Hologram, *Facts.UpgradeTarget));
		// The kind must have changed: the spot held the other kind at the click and holds the wanted kind now.
		AFGCentralStorageContainer* Now = Facts.Now;
		Check(FString::Printf(TEXT("C%s: replaced in place (as this client sees it)"), *Step),
			Now && SinkingDepot::IsSinkingDepot(Now) == bWantSinkingDepot && Facts.bWasSinkingDepot != bWantSinkingDepot,
			FString::Printf(TEXT("at the click: %s; now on the spot: %s (%s), %s"), Facts.bWasSinkingDepot ? TEXT("Sinking Depot") : TEXT("normal uploader"),
				*GetNameSafe(Now), Kind(Now), Now ? *CountUploaders(Now->GetWorld()) : TEXT("-")));
	}

	void ClientWaitForSetting(UWorld* World, const bool bWanted, const int32 Polls, TFunction<void(UWorld*, bool)> Next)
	{
		const ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		const bool bNow = Subsystem && Subsystem->AreVanillaUploadersSinking();
		// The recipe list replicates separately from the subsystem; wait for both.
		const bool bMenu = RecipeAvailable(World, OurRecipe()) != bWanted;
		if (bNow == bWanted && bMenu)
		{
			Next(World, true);
			return;
		}
		if (Polls * PollSeconds > MaxWaitSeconds)
		{
			Next(World, false);
			return;
		}
		Then(World, PollSeconds, [bWanted, Polls, Next](UWorld* W) { ClientWaitForSetting(W, bWanted, Polls + 1, Next); });
	}

	void ClientEnd(UWorld* World)
	{
		ClientWaitForSetting(World, false, 0, [](UWorld* W, const bool bArrived)
		{
			Check(TEXT("C6 setting off again: the Sinking Depot is back in this client's build menu"), bArrived && RecipeAvailable(W, OurRecipe()),
				FString::Printf(TEXT("arrived %d, recipe available %d"), bArrived, RecipeAvailable(W, OurRecipe())));
			Finish(W);
		});
	}

	void ClientSwapWhileHidden(UWorld* World)
	{
		ClientSwap(World, NormalRecipe(), TEXT("5 to normal while hidden"), true, true, [](UWorld* W, const FSwapFacts& Facts)
		{
			ClientCheckSwap(TEXT("5 to normal while hidden"), Facts, false);
			Shot(W, TEXT("5_hidden_swap"));
			ClientEnd(W);
		});
	}

	void ClientSettingOn(UWorld* World)
	{
		ClientWaitForSetting(World, true, 0, [](UWorld* W, const bool bArrived)
		{
			Check(TEXT("C4 setting on: the Sinking Depot left this client's build menu"), bArrived && !RecipeAvailable(W, OurRecipe()) && RecipeAvailable(W, NormalRecipe()),
				FString::Printf(TEXT("arrived %d, Sinking Depot recipe available %d, normal %d"), bArrived, RecipeAvailable(W, OurRecipe()), RecipeAvailable(W, NormalRecipe())));
			if (!bArrived)
			{
				Finish(W);
				return;
			}
			SinkingDepot::Dev::PrintThroughPanel(W, GC.Normal.Get(), [](UWorld* W2, const SinkingDepot::Dev::FPrintFacts& Facts)
			{
				Check(TEXT("C4 a normal uploader's panel has the AWESOME Sink tab"), Facts.Tabs == 2 && Facts.bSinkTabShown,
					FString::Printf(TEXT("tabs %d, sink tab shown after the click %d"), Facts.Tabs, Facts.bSinkTabShown));
				Check(TEXT("C4 the client sees the server's coupons"), Facts.CouponsText.EndsWith(TEXT(" 7")), Facts.CouponsText);
				Check(TEXT("C4 Print puts all 7 coupons in this client's inventory"), Facts.Inventory == CouponsGiven && Facts.Available == 0 && Facts.Status.Contains(TEXT("7 coupons")),
					FString::Printf(TEXT("inventory %d, still available %d, status '%s'"), Facts.Inventory, Facts.Available, *Facts.Status));
				Then(W2, 2.0f, ClientSwapWhileHidden);
			});
		});
	}

	UConfigPropertyBool* OwnSetting(UWorld* World)
	{
		UConfigPropertySection* Root = ASinkingDepotSubsystem::GetConfigRootSection(World);
		if (!Root)
		{
			return nullptr;
		}
		for (const TPair<FString, TObjectPtr<UConfigProperty>>& Pair : Root->SectionProperties)
		{
			if (Pair.Key.Equals(SinkingDepot::KeyVanillaUploadersSink, ESearchCase::IgnoreCase))
			{
				return Cast<UConfigPropertyBool>(Pair.Value);
			}
		}
		return nullptr;
	}

	/** Step 3: this client's own Mod Options value, set the way the menu sets it (saved, change event), must change nothing. */
	void ClientOwnSetting(UWorld* World)
	{
		UConfigPropertyBool* Own = OwnSetting(World);
		if (!Own)
		{
			Check(TEXT("C3 own setting found"), false, TEXT("this client has no VanillaUploadersSink in its Mod Options"));
			ClientSettingOn(World);
			return;
		}
		GC.bOwnSettingBefore = Own->Value;
		Own->Value = true;
		Own->MarkDirty();
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] client: own %s set on (was %d)"), SinkingDepot::KeyVanillaUploadersSink, GC.bOwnSettingBefore);
		Then(World, 6.0f, [](UWorld* W)
		{
			const ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(W);
			Check(TEXT("C3 this client's own setting changes nothing"), Subsystem && !Subsystem->AreVanillaUploadersSinking() && RecipeAvailable(W, OurRecipe())
				&& !SinkingDepot::Overflow::Runtime().bVanillaUploadersSink.load(),
				FString::Printf(TEXT("subsystem %d, server's value here %d, Sinking Depot in the build menu %d, local runtime %d"), Subsystem != nullptr,
					Subsystem && Subsystem->AreVanillaUploadersSinking(), RecipeAvailable(W, OurRecipe()), SinkingDepot::Overflow::Runtime().bVanillaUploadersSink.load()));
			if (UConfigPropertyBool* Own2 = OwnSetting(W))
			{
				Own2->Value = GC.bOwnSettingBefore;
				Own2->MarkDirty();
			}
			ClientSettingOn(W);
		});
	}

	void ClientSwaps(UWorld* World)
	{
		ClientSwap(World, NormalRecipe(), TEXT("1a no modifier"), false, false, [](UWorld* W, const FSwapFacts& Facts)
		{
			Check(TEXT("C1a this client's build gun uses the swap hologram"), Facts.bOurs, FString::Printf(TEXT("hologram %s"), *Facts.Hologram));
			Check(TEXT("C1a without the modifier: no swap"), !Facts.bTargeted && Facts.Now && SinkingDepot::IsSinkingDepot(Facts.Now),
				FString::Printf(TEXT("targeted %d (upgrade target %s), on the spot %s (%s)"), Facts.bTargeted, *Facts.UpgradeTarget, *GetNameSafe(Facts.Now), Kind(Facts.Now)));
			ClientSwap(W, NormalRecipe(), TEXT("1b to normal"), true, true, [](UWorld* W2, const FSwapFacts& Facts2)
			{
				ClientCheckSwap(TEXT("1b to normal"), Facts2, false);
				Shot(W2, TEXT("1_to_normal"));
				ClientSwap(W2, OurRecipe(), TEXT("2 to Sinking Depot"), true, true, [](UWorld* W3, const FSwapFacts& Facts3)
				{
					ClientCheckSwap(TEXT("2 to Sinking Depot"), Facts3, true);
					Shot(W3, TEXT("2_to_sinking_depot"));
					Then(W3, 2.0f, ClientOwnSetting);
				});
			});
		});
	}

	bool HasItems(UFGInventoryComponent* Inventory, const TSubclassOf<UFGRecipe> Recipe, UWorld* World)
	{
		if (!Inventory || !Recipe)
		{
			return false;
		}
		for (const FItemAmount& Amount : UFGRecipe::GetIngredients(World, Recipe))
		{
			if (Inventory->GetNumItems(Amount.ItemClass) < Amount.Amount)
			{
				return false;
			}
		}
		return true;
	}

	/** ClientWait polls every 3 s and gives up after 100 polls (5 min), well inside the run scripts' 1200 s wait. */
	constexpr float ClientWaitPollSeconds = 3.0f;
	constexpr int32 ClientWaitMaxPolls = 100;

	void ClientWait(UWorld* World, const int32 Polls)
	{
		APlayerController* Controller = nullptr;
		AFGCharacterPlayer* Player = LocalPlayer(World, Controller);
		// The nearest of each kind, anywhere: the test world has one of each (the server builds them). No radius: in the 0.3.4
		// hosted run of 05f C0 measured the Sinking Depot at 26 m, the server's spawn offset from the client's position
		// before the teleport, so the teleport may not reach the client, and the normal uploader was already 38 m away.
		AFGCentralStorageContainer* Ours = nullptr;
		AFGCentralStorageContainer* Normal = nullptr;
		float OursDist = -1.0f;
		float NormalDist = -1.0f;
		int32 NumOurs = 0;
		int32 NumNormal = 0;
		if (Player)
		{
			const FVector Here = Player->GetActorLocation();
			for (TActorIterator<AFGCentralStorageContainer> It(World); It; ++It)
			{
				if (!IsValid(*It))
				{
					continue;
				}
				const bool bOurs = SinkingDepot::IsSinkingDepot(*It);
				AFGCentralStorageContainer*& Slot = bOurs ? Ours : Normal;
				float& SlotDist = bOurs ? OursDist : NormalDist;
				++(bOurs ? NumOurs : NumNormal);
				const float Dist = FVector::Dist(It->GetActorLocation(), Here) / 100.0f;
				if (!Slot || Dist < SlotDist)
				{
					Slot = *It;
					SlotDist = Dist;
				}
			}
		}
		const ASinkingDepotSubsystem* Subsystem = ASinkingDepotSubsystem::Get(World);
		const bool bHasItems = Player && HasItems(Player->GetInventory(), NormalRecipe(), World);
		const bool bOurRecipe = RecipeAvailable(World, OurRecipe());
		const bool bNormalRecipe = RecipeAvailable(World, NormalRecipe());
		const bool bReady = Player && Ours && Normal && Subsystem && bHasItems && bOurRecipe && bNormalRecipe;
		const auto Parts = [&]()
		{
			return FString::Printf(TEXT("player %s at %s, Sinking Depot %s at %.0f m (%d in the world), normal uploader %s at %.0f m (%d), subsystem %d, holds a normal uploader's cost %d (holding %s), recipes %d/%d"),
				*GetNameSafe(Player), Player ? *Player->GetActorLocation().ToCompactString() : TEXT("-"), *GetNameSafe(Ours), OursDist, NumOurs,
				*GetNameSafe(Normal), NormalDist, NumNormal, Subsystem != nullptr, bHasItems, *Describe(CountInventory(Player ? Player->GetInventory() : nullptr)),
				bOurRecipe, bNormalRecipe);
		};
		if (!bReady)
		{
			if (Polls % 10 == 0)
			{
				UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] client waiting (poll %d of %d): %s"), Polls, ClientWaitMaxPolls, *Parts());
			}
			if (Polls < ClientWaitMaxPolls)
			{
				Then(World, ClientWaitPollSeconds, [Polls](UWorld* W) { ClientWait(W, Polls + 1); });
				return;
			}
			Check(TEXT("C0 setup"), false, FString::Printf(TEXT("not ready after %.0f s: %s"), ClientWaitMaxPolls * ClientWaitPollSeconds, *Parts()));
			Finish(World);
			return;
		}
		UE_LOG(LogSinkingDepot, Log, TEXT("[netswap] client ready (poll %d): %s"), Polls, *Parts());
		GC.Spot = Ours->GetActorLocation();
		GC.Normal = Normal;
		LogSinkingDepot.SetVerbosity(ELogVerbosity::Verbose);
		// Let the server's teleport and the last replication settle.
		Then(World, 5.0f, [](UWorld* W)
		{
			APlayerController* C = nullptr;
			AFGCharacterPlayer* P = LocalPlayer(W, C);
			const ASinkingDepotSubsystem* S = ASinkingDepotSubsystem::Get(W);
			Check(TEXT("C0 setup"), P && UploaderAt(W, GC.Spot) && GC.Normal.IsValid() && S && !S->AreVanillaUploadersSinking() && ASinkingDepotSwapHologram::IsInstalled(),
				FString::Printf(TEXT("Sinking Depot %s at %.0f m, normal uploader %s at %.0f m, server's setting %d, swap hologram %d, holding %s"),
					*GetNameSafe(UploaderAt(W, GC.Spot)), P ? FVector::Dist(P->GetActorLocation(), GC.Spot) / 100.0f : -1.0f, *GetNameSafe(GC.Normal.Get()),
					P && GC.Normal.IsValid() ? FVector::Dist(P->GetActorLocation(), GC.Normal->GetActorLocation()) / 100.0f : -1.0f,
					S && S->AreVanillaUploadersSinking(), ASinkingDepotSwapHologram::IsInstalled(), *Describe(CountInventory(P ? P->GetInventory() : nullptr))));
			ClientSwaps(W);
		});
	}
}
}

void SinkingDepot::Dev::NetSwapServer(UWorld* World)
{
	if (!World || World->GetNetMode() == NM_Standalone || World->GetNetMode() == NM_Client)
	{
		return;
	}
	UE_LOG(LogSinkingDepot, Warning, TEXT("[dev] -SinkingDepotNetSwapServer: waiting for a client"));
	SinkingDepot::NetSwapCheck::ServerWaitForClient(World, 0);
}

void SinkingDepot::Dev::NetSwapClient(UWorld* World)
{
	if (!World || World->GetNetMode() != NM_Client)
	{
		return;
	}
	UE_LOG(LogSinkingDepot, Warning, TEXT("[dev] -SinkingDepotNetSwapClient: waiting for the server's setup"));
	SinkingDepot::NetSwapCheck::ClientWait(World, 0);
}

#endif
