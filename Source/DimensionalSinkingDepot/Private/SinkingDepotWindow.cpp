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

	/**
	 * Dev builds only: proof line for the PostLoadGame hook (the offset should match SML's "This adjustment", the class
	 * should be real). A function of its own because preprocessor directives can't go inside the SUBSCRIBE macro's
	 * arguments (undefined behaviour; MSVC rejects them). Same #if as InstallHooks' only caller, so editor builds don't
	 * see an unused static function.
	 */
#if !WITH_EDITOR
	static void LogPostLoadProof(const IFGSaveInterface* SaveSelf, const AFGCentralStorageContainer* Self)
	{
#if SINKINGDEPOT_DEV_COMMANDS
		UE_LOG(LogSinkingDepot, Log, TEXT("[dev] PostLoadGame: hook this %p, container %p (offset 0x%llx), %s, loaded-from-save tag %d"),
			SaveSelf, Self, static_cast<unsigned long long>(reinterpret_cast<const uint8*>(SaveSelf) - reinterpret_cast<const uint8*>(Self)),
			*Self->GetClass()->GetName(), Self->Tags.Contains(LoadedFromSaveTag) ? 1 : 0);
#else
		(void)SaveSelf;
		(void)Self;
#endif
	}
#endif

	void InstallHooks()
	{
#if !WITH_EDITOR
		// Buildings coming out of a save get PostLoadGame (before their BeginPlay); mark them so the default paint skips them.
		// PostLoadGame_Implementation is declared by IFGSaveInterface, a secondary base, so MSVC compiles the override to
		// take 'this' as the IFGSaveInterface subobject and SML passes that pointer through unchanged (its log shows
		// "This adjustment: 0x2b8" for this hook). The handler's parameter is typed as the container but holds the
		// interface pointer: reinterpret it as the interface (no adjustment), then static_cast down (subtracts the offset).
		// Typing the lambda parameter as IFGSaveInterface* would not work: the implicit upcast would add the offset again.
		// Using the parameter as the container directly reads and writes 0x2b8 bytes off (0.1.0-0.3.1).
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(AFGCentralStorageContainer::PostLoadGame_Implementation, GetMutableDefault<AFGCentralStorageContainer>(),
			[](AFGCentralStorageContainer* RawSelf, int32 SaveVersion, int32 GameVersion)
			{
				IFGSaveInterface* SaveSelf = reinterpret_cast<IFGSaveInterface*>(RawSelf);
				AFGCentralStorageContainer* Self = static_cast<AFGCentralStorageContainer*>(SaveSelf);
				if (SinkingDepot::IsSinkingDepot(Self))
				{
					Self->Tags.AddUnique(LoadedFromSaveTag);
				}
				LogPostLoadProof(SaveSelf, Self);
			});
		SUBSCRIBE_METHOD_VIRTUAL_AFTER(AFGBuildableFactory::OnBuildEffectFinished, GetMutableDefault<AFGCentralStorageContainer>(),
			[](AFGBuildableFactory* Self) { OnBuildingReady(Self); });
		UE_LOG(LogSinkingDepot, Log, TEXT("Installed the grinder window hooks"));
#endif
	}
}
