#pragma once

#include "CoreMinimal.h"
#include "FGSaveInterface.h"
#include "SinkingDepotConvertTypes.h"
#include "Subsystem/ModSubsystem.h"
#include "Templates/SubclassOf.h"
#include "SinkingDepotSubsystem.generated.h"

class AFGSchematicManager;
class UConfigPropertySection;
class UFGSchematic;

/**
 * Glue for the Dimensional Sinking Depot. Spawned on the server or host and replicated to clients.
 *
 * Server:
 * - Mirrors the host's "sink when the uploader can't keep up" setting into the factory-tick hook.
 * - Caches the depot and AWESOME Sink subsystems for the hook, which may run off the game thread.
 * - Grants the mod's schematic whenever the vanilla Dimensional Depot research is purchased, including saves that
 *   already had it before the mod was installed.
 * - Publishes which Sinking Depots are sinking right now (ActiveSinkers), for the grinder window.
 * - Holds the undo record of the last "convert to vanilla uploaders" command. The subsystem is saved only while that
 *   record exists, so worlds that never used the command carry nothing of this mod outside its buildings.
 * Everyone (except a dedicated server, which draws nothing): turns grinder windows on and off from ActiveSinkers.
 */
UCLASS()
class DIMENSIONALSINKINGDEPOT_API ASinkingDepotSubsystem : public AModSubsystem, public IFGSaveInterface
{
	GENERATED_BODY()

public:
	ASinkingDepotSubsystem();

	/** Returns the subsystem in this world, or null (main menu, clients). */
	static ASinkingDepotSubsystem* Get(UWorld* World);

	/** Returns this mod's live configuration root section, or null if the configuration is not registered. */
	static UConfigPropertySection* GetConfigRootSection(const UWorld* World);

	/** True for a setting key the console can change (SinkWhenUploaderCantKeepUp, RequirePower, VanillaUploadersSink). */
	static bool IsSettingKey(const FString& Key);

	/** Sets one of this machine's settings, saves it to the config file, and applies it (server, host or single player only). */
	static bool SetBoolSetting(const UWorld* World, const FString& Key, bool bValue, FString& OutMessage);

	/** Writes the current setting, cached subsystems, counters and unlock state to the output device and the log. */
	void DescribeStatus(FOutputDevice& Ar) const;

	/** Grants our schematic if the Dimensional Depot research is purchased. Returns true if it is (now) unlocked. */
	bool GrantIfResearched(const TCHAR* Reason);

	TSubclassOf<UFGSchematic> GetDepotResearch() const { return DepotResearch; }

	/**
	 * Everyone: the host's or server's VanillaUploadersSink setting (replicated), so clients give normal uploaders the
	 * AWESOME Sink tab only when the host has them sinking.
	 */
	bool AreVanillaUploadersSinking() const { return bVanillaUploadersSinkReplicated; }

	/**
	 * Server: hides the Sinking Depot from the build menu while normal uploaders sink (VanillaUploadersSink on) and shows
	 * it again when the setting is off, by removing or re-adding its recipe in the recipe manager (replicated to clients).
	 * Only once the building is unlocked. Returns true if the recipe is available afterwards.
	 */
	bool ApplyRecipeVisibility(const TCHAR* Reason);

	/** True if this building's grinder should be running (it sank something within the last moment). */
	bool IsGrinderActive(const AActor* Building) const;

	/** Server: keeps a building's grinder running regardless of activity (used by the development showcase). */
	void SetForcedActive(AActor* Building, bool bForced);

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	// IFGSaveInterface: saved only while there is something to undo.
	virtual void PreSaveGame_Implementation(int32 SaveVersion, int32 GameVersion) override {}
	virtual void PostSaveGame_Implementation(int32 SaveVersion, int32 GameVersion) override {}
	virtual void PreLoadGame_Implementation(int32 SaveVersion, int32 GameVersion) override {}
	virtual void PostLoadGame_Implementation(int32 SaveVersion, int32 GameVersion) override;
	virtual void GatherDependencies_Implementation(TArray<UObject*>& OutDependentObjects) override {}
	virtual bool NeedTransform_Implementation() override { return false; }
	virtual bool ShouldSave_Implementation() const override { return !UndoRecords.IsEmpty(); }

	/** Server: the undo record of the last conversion (empty if there is nothing to undo). */
	const TArray<FSinkingDepotConvertRecord>& GetUndoRecords() const { return UndoRecords; }
	void SetUndoRecords(TArray<FSinkingDepotConvertRecord>&& Records) { UndoRecords = MoveTemp(Records); }

	/** Server: the last convert or undo summary, shown by SinkingDepot.Status (a backup save finishes after the command returns). */
	void SetLastConvertResult(const FString& Summary) { LastConvertResult = Summary; }

protected:
	virtual void Init() override;
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	/** Server only (enabled in BeginPlay): refreshes the per-item states the factory-tick hook reads. */
	virtual void Tick(float DeltaSeconds) override;

private:
	void CacheGameSubsystems();
	void ClearGameSubsystems() const;
	void BindDelegates();
	void UnbindDelegates();
	void ApplyConfig(const TCHAR* Reason);
	bool ReadBoolSetting(const TCHAR* Key, bool bDefault) const;
	static float ReadSinkPowerMW();

	void OnNextTickAfterBeginPlay();
	void OnWatchdog();

	/** Server: rebuilds ActiveSinkers from the hook's activity record and pushes it out if it changed. */
	void UpdateActiveSinkers();

	/** Everyone: switches grinder windows to match ActiveSinkers, changing only buildings whose state differs. */
	void ApplyActiveSinkers();

	UFUNCTION()
	void OnRep_ActiveSinkers();

	UFUNCTION()
	void OnConfigValueChanged();

	UFUNCTION()
	void OnSchematicPurchased(TSubclassOf<UFGSchematic> Schematic);

	/** Loaded once; held here so they stay loaded for the world's lifetime. */
	UPROPERTY(Transient)
	TSubclassOf<UFGSchematic> OwnSchematic;

	UPROPERTY(Transient)
	TSubclassOf<UFGSchematic> DepotResearch;

	/** Server: what the last convert command changed, for the undo command. Saved (see ShouldSave). */
	UPROPERTY(SaveGame)
	TArray<FSinkingDepotConvertRecord> UndoRecords;

	FString LastConvertResult;

	TWeakObjectPtr<UConfigPropertySection> BoundConfigSection;
	TWeakObjectPtr<AFGSchematicManager> BoundSchematicManager;

	/** Sinking Depots that sank something recently. Replicated; it only changes when a building starts or stops. */
	UPROPERTY(ReplicatedUsing = OnRep_ActiveSinkers)
	TArray<TObjectPtr<AActor>> ActiveSinkers;

	/** The host's or server's VanillaUploadersSink, for clients' AWESOME Sink tab. */
	UPROPERTY(Replicated)
	bool bVanillaUploadersSinkReplicated = false;

	/** What this machine's windows were last set to, so only changes are applied. */
	TSet<TWeakObjectPtr<AActor>> AppliedActive;

	/** Server: buildings kept running by SetForcedActive. */
	TSet<TWeakObjectPtr<AActor>> ForcedActive;

	bool bAppliedCantKeepUp = true;
	bool bAppliedRequirePower = false;
	bool bAppliedVanillaSinks = false;
	FTimerHandle WatchdogTimer;
	FTimerHandle ActivityTimer;
};
