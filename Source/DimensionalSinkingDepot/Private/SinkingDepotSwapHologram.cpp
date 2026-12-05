#include "SinkingDepotSwapHologram.h"

#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildableWire.h"
#include "Buildables/FGCentralStorageContainer.h"
#include "FGCircuitConnectionComponent.h"
#include "FGDismantleInterface.h"
#include "FGGameState.h"
#include "FGInventoryComponent.h"
#include "Net/UnrealNetwork.h"
#include "SinkingDepotConstants.h"
#include "SinkingDepotConvert.h"
#include "SinkingDepotLog.h"
#include "SinkingDepotOverflow.h"
#include "UObject/UnrealType.h"

namespace
{
	/**
	 * How far the hologram may stand from the building it replaces. TryUpgrade puts it exactly on the building; the
	 * check catches a stale target (the hologram moved off it without TryUpgrade running again) and, on the server,
	 * a construct message naming a building somewhere else.
	 */
	constexpr double MaxSwapOffset = 50.0;
}

void ASinkingDepotSwapHologram::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(ASinkingDepotSwapHologram, mSwapTarget);
}

bool ASinkingDepotSwapHologram::IsValidSwapTarget(const AFGCentralStorageContainer* Target) const
{
	if (!IsValid(Target))
	{
		return false;
	}
	const UClass* Building = GetBuildClass();
	const bool bOtherKind = (SinkingDepot::IsSinkingDepotClass(Building) && SinkingDepot::IsVanillaUploader(Target))
		|| (SinkingDepot::IsVanillaUploaderClass(Building) && SinkingDepot::IsSinkingDepot(Target));
	// Inside a blueprint designer only the same designer's buildings, outside it only buildings outside one.
	return bOtherKind && Target->GetBlueprintDesigner() == GetBlueprintDesigner();
}

bool ASinkingDepotSwapHologram::TryUpgrade(const FHitResult& HitResult)
{
	mSwapTarget = nullptr;
	// Like the game's splitters: replace only while the guideline-snap modifier is held, so that aiming at the other
	// kind without it still stacks on top.
	if (mSnapToGuideLines)
	{
		AFGCentralStorageContainer* Target = Cast<AFGCentralStorageContainer>(HitResult.GetActor());
		if (IsValidSwapTarget(Target))
		{
			mSwapTarget = Target;
			SetActorTransform(Target->GetActorTransform());
			return true;
		}
	}
	return Super::TryUpgrade(HitResult);
}

AActor* ASinkingDepotSwapHologram::GetUpgradedActor() const
{
	AFGCentralStorageContainer* Target = mSwapTarget.Get();
	if (!IsValidSwapTarget(Target) || FVector::DistSquared(GetActorLocation(), Target->GetActorLocation()) > FMath::Square(MaxSwapOffset))
	{
		return Super::GetUpgradedActor();
	}
	return Target;
}

AActor* ASinkingDepotSwapHologram::Construct(TArray<AActor*>& OutChildren, FNetConstructionID ConstructionID)
{
	// The build gun calls this on the server, after PreUpgrade and before it refunds and dismantles the old building.
	AFGCentralStorageContainer* Old = Cast<AFGCentralStorageContainer>(GetUpgradedActor());

	// Super's AFGBuildableHologram::ConfigureComponents (upgrade branch, game DLL 520140) moves the belt to the new
	// building itself, and re-attaches each power wire to a free power connection on the new building. A wire it can't
	// re-attach (a normal uploader has no power connection) it logs ("Was unable to reattach wire to new buildable
	// during upgrade") and destroys without a refund, and the build gun's refund of Old, which runs later, no longer
	// sees it. So note each wire's refund now; MoveForSwap gives back the ones that get destroyed.
	TArray<TPair<TWeakObjectPtr<AFGBuildableWire>, TArray<FInventoryStack>>> Wires;
	if (Old)
	{
		const AFGGameState* State = GetWorld() ? GetWorld()->GetGameState<AFGGameState>() : nullptr;
		const bool bNoCost = State && State->GetCheatNoCost();
		TInlineComponentArray<UFGCircuitConnectionComponent*> Connections(Old);
		for (const UFGCircuitConnectionComponent* Connection : Connections)
		{
			TArray<AFGBuildableWire*> ConnectionWires;
			Connection->GetWires(ConnectionWires);
			for (AFGBuildableWire* Wire : ConnectionWires)
			{
				if (IsValid(Wire))
				{
					TArray<FInventoryStack> Refund;
					IFGDismantleInterface::Execute_GetDismantleRefund(Wire, Refund, bNoCost);
					Wires.Emplace(Wire, MoveTemp(Refund));
				}
			}
		}
	}

	AActor* Built = Super::Construct(OutChildren, ConstructionID);
	AFGCentralStorageContainer* New = Cast<AFGCentralStorageContainer>(Built);
	if (Old && New)
	{
		TArray<FInventoryStack> LostWireRefund;
		int32 LostWires = 0;
		for (const TPair<TWeakObjectPtr<AFGBuildableWire>, TArray<FInventoryStack>>& Wire : Wires)
		{
			if (!Wire.Key.IsValid())
			{
				++LostWires;
				LostWireRefund.Append(Wire.Value);
			}
		}
		SinkingDepot::Convert::MoveForSwap(Old, New, LostWires, LostWireRefund);
	}
	return Built;
}

bool ASinkingDepotSwapHologram::IsInstalled()
{
	const FClassProperty* Property = FindFProperty<FClassProperty>(AFGBuildable::StaticClass(), TEXT("mHologramClass"));
	for (const TCHAR* Path : {SinkingDepot::VanillaUploaderClassPath, SinkingDepot::BuildClassPath})
	{
		const UClass* Class = LoadClass<AFGBuildable>(nullptr, Path);
		const UObject* Default = Class ? Class->GetDefaultObject() : nullptr;
		if (!Property || !Default || Property->GetObjectPropertyValue_InContainer(Default) != StaticClass())
		{
			return false;
		}
	}
	return true;
}

int32 ASinkingDepotSwapHologram::Install(const TCHAR* When, TArray<TObjectPtr<UClass>>* KeepLoaded)
{
	const FClassProperty* Property = FindFProperty<FClassProperty>(AFGBuildable::StaticClass(), TEXT("mHologramClass"));
	if (!Property)
	{
		UE_LOG(LogSinkingDepot, Warning, TEXT("Build gun swap unavailable: AFGBuildable::mHologramClass not found"));
		return 0;
	}
	int32 Installed = 0;
	int32 SetNow = 0;
	for (const TCHAR* Path : {SinkingDepot::VanillaUploaderClassPath, SinkingDepot::BuildClassPath})
	{
		UClass* Class = LoadClass<AFGBuildable>(nullptr, Path);
		UObject* Default = Class ? Class->GetDefaultObject() : nullptr;
		if (!Default)
		{
			UE_LOG(LogSinkingDepot, Warning, TEXT("Build gun swap: %s could not be loaded"), Path);
			continue;
		}
		if (KeepLoaded)
		{
			KeepLoaded->AddUnique(Class);
		}
		const UObject* Current = Property->GetObjectPropertyValue_InContainer(Default);
		if (Current == StaticClass())
		{
			++Installed;
			continue;
		}
		if (Current != AFGStackableStorageHologram::StaticClass())
		{
			// Another mod gave this building its own hologram; leave it alone (that building just can't be swapped).
			UE_LOG(LogSinkingDepot, Warning, TEXT("Build gun swap unavailable for %s: its hologram is %s, not the game's own"), *Class->GetName(), *GetNameSafe(Current));
			continue;
		}
		Property->SetObjectPropertyValue_InContainer(Default, StaticClass());
		++Installed;
		++SetNow;
	}
	UE_LOG(LogSinkingDepot, Log, TEXT("Build gun swap (%s): hologram on %d of 2 buildings (%d set now)"), When, Installed, SetNow);
	return Installed;
}
