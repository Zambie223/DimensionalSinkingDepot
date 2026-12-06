#pragma once

#include "CoreMinimal.h"

// Development aids (SinkingDepot.Dev.*). Set in DimensionalSinkingDepot.Build.cs; 0 for releases.
#ifndef SINKINGDEPOT_DEV_COMMANDS
#define SINKINGDEPOT_DEV_COMMANDS 0
#endif

class UWorld;

namespace SinkingDepot::Dev
{
	/** Logs that development commands are compiled in. Does nothing unless SINKINGDEPOT_DEV_COMMANDS is 1. */
	void Install();

	/**
	 * Called by the subsystem's BeginPlay on the server or host. Runs the command-line test flags:
	 * - -SinkingDepotShowcase: spawns a vanilla uploader and Sinking Depots and takes screenshots.
	 * - -SinkingDepotDevKit: grants the research and fills the depot with building ingredients.
	 * - -SinkingDepotDevBuild: builds one with the real build gun.
	 * - -SinkingDepotMenuCheck: opens the build menu and searches for the building.
	 * - -SinkingDepotServerShowcase: on a dedicated server, spawns the showcase once a player has joined.
	 * - -SinkingDepotRegression: self-checking run over the shipping code paths (PASS/FAIL lines in the log).
	 * - -SinkingDepotBeltCheck / -SinkingDepotIconRender: belt build diagnostics and build-gun icon renders.
	 */
	void OnWorldReady(UWorld* World);

	/**
	 * Called by the subsystem's BeginPlay on clients. With -SinkingDepotClientCheck it waits for a Sinking Depot to
	 * replicate, then logs what this client sees (unlock, paint, grinder state) and takes screenshots.
	 */
	void OnClientWorldReady(UWorld* World);

	/**
	 * -SinkingDepotUIProbe (SinkingDepotUIProbe.cpp), single player or host: 35 s in, logs ("[uiprobe]") the layout,
	 * properties and functions of the uploader, AWESOME Sink and station panels and the shared window frame, then
	 * opens a Sinking Depot's and an AWESOME Sink's panel and logs their live trees, with screenshots.
	 */
	void UIProbe(UWorld* World);

	/**
	 * -SinkingDepotSinkTabCheck (SinkingDepotSinkTabCheck.cpp), single player or host: 35 s in, self-checks the AWESOME
	 * Sink tab (two tabs on a Sinking Depot, switching, printing coupons, a reused panel on a vanilla uploader) and logs
	 * "[sinktab] CHECK ..." lines, "[sinktab] RESULT n/m" and screenshots SinkingDepotShowcase_sinktab_*.png.
	 */
	void SinkTabCheck(UWorld* World);

	/**
	 * Multiplayer AWESOME Sink tab check (SinkingDepotSinkTabCheck.cpp). -SinkingDepotSinkTabServer (listen host or
	 * dedicated server) spawns two Sinking Depots near the first joined client, 15 m and 60 m away, and sets 7 coupons;
	 * -SinkingDepotSinkTabClient (that client) prints through the real panel: refused at the far one, all 7 at the near
	 * one. Both log "[sinktab] CHECK ..." and "[sinktab] RESULT n/m"; the client's last screenshot is sinktab_done.
	 */
	void SinkTabNetServer(UWorld* World);
	void SinkTabNetClient(UWorld* World);

	/** -SinkingDepotTabLab: diagnostic for the window frame's tabs; logs "[tablab] ..." lines, ending with "[tablab] done". */
	void TabLab(UWorld* World);

	/** What this machine saw when it printed coupons through a building's real panel (PrintThroughPanel). */
	struct FPrintFacts
	{
		int32 Tabs = -1;
		bool bSinkTabShown = false;
		FString CouponsText;
		/** Coupons in this player's inventory and still available to print, 3 s after the click. */
		int32 Inventory = -1;
		int32 Available = -1;
		FString Status;
	};

	/**
	 * (SinkingDepotSinkTabCheck.cpp) Opens Building's panel on this machine, clicks its second tab and then Print with
	 * the same Slate clicks as the sink tab check, closes the panel and reports what it saw. Done runs about 8 s later.
	 */
	void PrintThroughPanel(UWorld* World, class AFGBuildable* Building, TFunction<void(UWorld*, const FPrintFacts&)> Done);

	/**
	 * Multiplayer check of 0.3.4 (SinkingDepotNetSwapCheck.cpp). -SinkingDepotNetSwapServer (listen host or dedicated
	 * server) sets up a wired Sinking Depot fed by a storage container, a normal uploader and 7 coupons beside the first
	 * joined client, with real costs. -SinkingDepotNetSwapClient (that client), with its real build gun: no swap without
	 * the snap modifier, swap to a normal uploader and back, a change of its own Mod Options value that must change
	 * nothing; then, after the server switches VanillaUploadersSink on, the Sinking Depot gone from its build menu, coupons
	 * printed at the normal uploader, and a swap to a normal uploader while hidden. The server checks every swap's moved
	 * items, belt, wire refund and exact cost. Both log "[netswap] CHECK ..." and "[netswap] RESULT n/m".
	 */
	void NetSwapServer(UWorld* World);
	void NetSwapClient(UWorld* World);

	/**
	 * -SinkingDepotModOptionsShot (single player, SinkingDepotDevCommands.cpp): logs the keys the game maps to the build
	 * gun's snap-to-guidelines action ("[keys] ..."), then opens Pause > Mods and takes
	 * SinkingDepotShowcase_screen_5_modoptions.png; "[screens] done" last.
	 */
	void ModOptionsShot(UWorld* World);
}
