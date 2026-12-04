#include "SinkingDepotWindow.h"

#include "SinkingDepotConstants.h"
#include "SinkingDepotLog.h"
#include "SinkingDepotOverflow.h"
#include "SinkingDepotSubsystem.h"

#include "Buildables/FGBuildableFactory.h"
#include "Buildables/FGCentralStorageContainer.h"
#include "Components/MeshComponent.h"
#include "Engine/World.h"
#include "FGFactoryColoringTypes.h"
#include "TimerManager.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Patching/NativeHookManager.h"

namespace SinkingDepot::Window
{
	namespace
	{
		UMaterialInterface* GrinderMaterial()
		{
			// Loaded on first use (game thread). The material lives in the mod's pak, so it stays loaded once found.
			// A failed load is not retried: it would be a blocking lookup plus an error line on every call.
			static TWeakObjectPtr<UMaterialInterface> Cached;
			static bool bLoadFailed = false;
			if (!Cached.IsValid() && !bLoadFailed)
			{
				Cached = LoadObject<UMaterialInterface>(nullptr, GrinderMaterialPath);
				if (!Cached.IsValid())
				{
					bLoadFailed = true;
					UE_LOG(LogSinkingDepot, Error, TEXT("Could not load %s; Sinking Depots keep the vanilla window"), GrinderMaterialPath);
				}
			}
			return Cached.Get();
		}

		bool IsVanillaWindow(const UMaterialInterface* Material)
		{
			static const FName WindowName(VanillaWindowMaterialName);
			return Material && Material->GetFName() == WindowName;
		}

		bool IsOurGrinder(const UMaterialInterface* Material, const UMaterialInterface* Grinder)
		{
			const UMaterialInstanceDynamic* Dynamic = Cast<UMaterialInstanceDynamic>(Material);
			return Dynamic && Grinder && Dynamic->Parent == Grinder;
		}

		void SetParameters(UMaterialInstanceDynamic* Dynamic, const bool bActive)
		{
			Dynamic->SetScalarParameterValue(TEXT("Speed"), bActive ? GrinderActiveSpeed : 0.0f);
			Dynamic->SetScalarParameterValue(TEXT("Glow"), bActive ? GrinderActiveGlow : 0.0f);
		}

		/** Visits every grinder window instance on the building, creating them first if bCreate is set. */
		template <typename FunctionType>
		int32 ForEachGrinder(AActor* Building, const bool bCreate, FunctionType&& Function)
		{
			UMaterialInterface* Grinder = GrinderMaterial();
			if (!Building || !Grinder || Building->GetNetMode() == NM_DedicatedServer)
			{
				return 0;
			}
			int32 Count = 0;
			TInlineComponentArray<UMeshComponent*> Meshes(Building);
			for (UMeshComponent* Mesh : Meshes)
			{
				for (int32 Slot = 0; Mesh && Slot < Mesh->GetNumMaterials(); ++Slot)
				{
					UMaterialInterface* Material = Mesh->GetMaterial(Slot);
					UMaterialInstanceDynamic* Dynamic = nullptr;
					if (IsOurGrinder(Material, Grinder))
					{
						Dynamic = Cast<UMaterialInstanceDynamic>(Material);
					}
					else if (bCreate && IsVanillaWindow(Material))
					{
						Dynamic = UMaterialInstanceDynamic::Create(Grinder, Mesh);
						Mesh->SetMaterial(Slot, Dynamic);
					}
					if (Dynamic)
					{
						Function(Dynamic);
						++Count;
					}
				}
			}
			return Count;
		}

		void OnBuildingReady(AActor* Building)
		{
			if (SinkingDepot::IsSinkingDepot(Building))
			{
				Apply(Building);
			}
		}

		/**
		 * Server: on the tick after BeginPlay (the build gun applies the player's paint before BeginPlay, but give it
		 * a tick anyway), paint a newly placed building with the default scheme, unless it came out of a save or the
		 * player's paint for new buildings isn't the factory default.
		 */
		void ScheduleDefaultPaint(AFGCentralStorageContainer* Self)
		{
			if (!Self->HasAuthority() || !Self->GetWorld())
			{
				return;
			}
			const TWeakObjectPtr<AFGCentralStorageContainer> Weak(Self);
			Self->GetWorld()->GetTimerManager().SetTimerForNextTick(FTimerDelegate::CreateWeakLambda(Self, [Weak]()
			{
				AFGCentralStorageContainer* Building = Weak.Get();
				if (!Building || Building->Tags.Contains(LoadedFromSaveTag))
				{
					return;
				}
				static const FName FactoryDefault(FactoryDefaultSwatchName);
				const TSubclassOf<UFGFactoryCustomizationDescriptor_Swatch> Swatch = Building->GetCustomizationData_Native().SwatchDesc;
				if (Swatch && Swatch->GetFName() != FactoryDefault)
				{
					return; // The player chose a paint for new buildings; respect it.
				}
				ApplyDefaultPaint(Building);
			}));
		}
	}

	void ApplyDefaultPaint(AFGBuildable* Building)
	{
		UClass* Custom = LoadClass<UFGFactoryCustomizationDescriptor_Swatch>(nullptr, CustomSwatchClassPath);
		if (!Building || !Custom)
		{
			return;
		}
		FFactoryCustomizationData Data = Building->GetCustomizationData_Native();
		Data.SwatchDesc = Custom;
		Data.OverrideColorData.PrimaryColor = DefaultPrimaryColor;
		Data.OverrideColorData.SecondaryColor = DefaultSecondaryColor;
		Building->SetCustomizationData_Native(Data);
	}

	int32 Apply(AActor* Building)
	{
		// The replicated subsystem knows whether this building is sinking right now (also for late joiners and
		// buildings that stream in after the state changed).
		const ASinkingDepotSubsystem* Subsystem = Building ? ASinkingDepotSubsystem::Get(Building->GetWorld()) : nullptr;
		const bool bActive = Subsystem && Subsystem->IsGrinderActive(Building);
		return ForEachGrinder(Building, true, [bActive](UMaterialInstanceDynamic* Dynamic) { SetParameters(Dynamic, bActive); });
	}

	void SetActive(AActor* Building, const bool bActive)
	{
		ForEachGrinder(Building, false, [bActive](UMaterialInstanceDynamic* Dynamic) { SetParameters(Dynamic, bActive); });
	}

	void OnBuildingBeginPlay(AFGCentralStorageContainer* Building)
	{
		Apply(Building);
		ScheduleDefaultPaint(Building);
	}

	// Both helpers below exist because preprocessor directives can't go inside the SUBSCRIBE macro's arguments
	// (undefined behaviour; MSVC rejects them). Same #if as InstallHooks, their only caller, so editor builds don't see
	// unused static functions.
#if !WITH_EDITOR
	/**
	 * The container behind the PostLoadGame hook's interface 'this' (see InstallHooks), through UObject, so it is
	 * right whatever the interface's offset is, and null for anything that isn't a container.
	 */
	static AFGCentralStorageContainer* ContainerFromSaveInterface(IFGSaveInterface* Interface)
	{
		return Interface ? Cast<AFGCentralStorageContainer>(Interface->_getUObject()) : nullptr;
	}

	/**
	 * Dev builds only: proof line for the PostLoadGame hook. The offset is where IFGSaveInterface sits in the container
	 * (0x2b8 on Windows); the class should be real. On Linux this line proves the hook fires at all.
	 */
	static void LogPostLoadProof(const void* Raw, const AFGCentralStorageContainer* Self)
	{
#if SINKINGDEPOT_DEV_COMMANDS
		UE_LOG(LogSinkingDepot, Log, TEXT("[dev] PostLoadGame: hook this %p, container %p (offset 0x%llx), %s, loaded-from-save tag %d"),
			Raw, Self, static_cast<unsigned long long>(static_cast<const uint8*>(Raw) - reinterpret_cast<const uint8*>(Self)),
			*Self->GetClass()->GetName(), Self->Tags.Contains(LoadedFromSaveTag) ? 1 : 0);
#else
		(void)Raw;
		(void)Self;
#endif
	}
#endif

	void InstallHooks()
	{
#if !WITH_EDITOR
		// Buildings coming out of a save get PostLoadGame (before their BeginPlay); mark them so the default paint skips them.
		// PostLoadGame_Implementation is declared by IFGSaveInterface, a secondary base, and the game calls it through
		// that interface's vtable slot. Hooked through the interface method, with the container default object's
		// interface subobject as the sample, the handler gets the interface 'this' on both ABIs:
		// - Windows (MSVC): the slot holds the override itself, which takes the interface 'this'. 0.1.0-0.3.1 hooked
		//   &AFGCentralStorageContainer::PostLoadGame_Implementation and read that pointer as the container, 0x2b8 bytes
		//   off (fixed in 0.3.2 by adjusting it).
		// - Linux (clang): the slot holds a "non-virtual thunk" that clang emits as a full copy of the body, so hooking
		//   the class method (the primary-vtable entry) never fired on the game's path, through 0.3.3.
		IFGSaveInterface* SaveSample = GetMutableDefault<AFGCentralStorageContainer>();
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(IFGSaveInterface::PostLoadGame_Implementation, SaveSample,
			[](IFGSaveInterface* Interface, int32 SaveVersion, int32 GameVersion)
			{
				AFGCentralStorageContainer* Self = ContainerFromSaveInterface(Interface);
				if (!Self)
				{
					return;
				}
				if (SinkingDepot::IsSinkingDepot(Self))
				{
					Self->Tags.AddUnique(LoadedFromSaveTag);
				}
				LogPostLoadProof(Interface, Self);
			});
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(AFGBuildableFactory::OnBuildEffectFinished, GetMutableDefault<AFGCentralStorageContainer>(),
			[](AFGBuildableFactory* Self) { OnBuildingReady(Self); });
		UE_LOG(LogSinkingDepot, Log, TEXT("Installed the grinder window hooks"));
#endif
	}
}
