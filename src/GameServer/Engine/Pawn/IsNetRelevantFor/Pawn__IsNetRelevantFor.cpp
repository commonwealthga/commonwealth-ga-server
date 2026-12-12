#include "src/GameServer/Engine/Pawn/IsNetRelevantFor/Pawn__IsNetRelevantFor.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/GameServer/Utils/StealthVisibility/StealthVisibility.hpp"
#include "src/Utils/Logger/Logger.hpp"

namespace {
// One line per (wearer, viewer) pair kept relevant by a stealth scanner.
void LogScannerRevealOnce(int wearerId, int viewerId, const ATgPawn* viewer) {
	static std::unordered_set<unsigned long long> s_seen;
	const unsigned long long key =
		((unsigned long long)(unsigned)wearerId << 32) | (unsigned)viewerId;
	if (!s_seen.insert(key).second) return;
	Logger::Log("stealth",
		"[relevant] scanner reveal keeps stealthed pawn relevant wearer=%d viewer=%d "
		"slot0={eg=%d range=%d see4=%d} slot1={eg=%d range=%d see4=%d}\n",
		wearerId, viewerId,
		viewer->r_ScannerSettings[0].EffectGroupId, viewer->r_ScannerSettings[0].Scanner_Range,
		viewer->r_ScannerSettings[0].Scanner_SeeFlag[StealthVisibility::kSeeFlagStealthedPlayers],
		viewer->r_ScannerSettings[1].EffectGroupId, viewer->r_ScannerSettings[1].Scanner_Range,
		viewer->r_ScannerSettings[1].Scanner_SeeFlag[StealthVisibility::kSeeFlagStealthedPlayers]);
}
}  // namespace

// Return type is `int`, not `bool`: the native is a UE3 UBOOL (a DWORD), and a
// bool hook would only set AL on the pass-through, leaving EAX's upper bits as
// whatever the original left there. The engine reads the full return value.
int __fastcall Pawn__IsNetRelevantFor::Call(APawn* Pawn, void* edx, AActor* RealViewer,
                                            AActor* ViewTarget, float* SrcLocation) {
	// Only player-controlled TgPawns get the per-viewer stealth treatment. Their
	// bAlwaysRelevant is cleared at spawn (SpawnPlayerCharacter) so the engine
	// actually consults this relevance test for them — an always-relevant actor
	// skips it, which is why the gate previously had no effect. Everything else
	// (bots, deployables, …) uses the engine's own decision.
	ATgPawn* pawn = nullptr;
	if (Pawn != nullptr && ObjectClassCache::ClassNameContains((UObject*)Pawn, "TgPawn")) {
		AController* ctrl = Pawn->Controller;
		if (ctrl != nullptr && ObjectClassCache::ClassNameContains((UObject*)ctrl, "PlayerController"))
			pawn = (ATgPawn*)Pawn;
	}
	if (pawn == nullptr)
		return CallOriginal(Pawn, edx, RealViewer, ViewTarget, SrcLocation);

	// Emulated bAlwaysRelevant: a player pawn is relevant to every connection
	// unless its cloak is hidden from THIS viewer. Stealthed NPCs never reach here
	// (they aren't PlayerController-controlled), so their audio cues/rep survive.
	if (!pawn->r_bIsStealthed) return 1;

	// Resolve the viewing pawn: the connection's ViewTarget, else the viewer
	// controller's pawn. No viewer => can't prove it's an enemy => keep relevant.
	ATgPawn* viewer = nullptr;
	if (ViewTarget != nullptr && ObjectClassCache::ClassNameContains((UObject*)ViewTarget, "TgPawn")) {
		viewer = (ATgPawn*)ViewTarget;
	} else if (RealViewer != nullptr &&
	           ObjectClassCache::ClassNameContains((UObject*)RealViewer, "PlayerController")) {
		APawn* viewerPawn = ((APlayerController*)RealViewer)->Pawn;
		if (viewerPawn != nullptr && ObjectClassCache::ClassNameContains((UObject*)viewerPawn, "TgPawn"))
			viewer = (ATgPawn*)viewerPawn;
	}
	if (viewer == nullptr) return 1;

	// Friendlies see the cloak; stealth only hides from enemies.
	if (!pawn->IsEnemy((AActor*)viewer)) return 1;

	// Revealed to this viewer => stay relevant. These are the clauses of
	// ATgPawn::ShouldUpdateStealthedFor (the client's own body-hide predicate):
	//   - damage/scanner reveal scalar   (m_fMakeVisibleCurrent)
	//   - deployable-sensor alert bit    (r_nSensorAlertLevel)
	//   - the viewer's personal scanner  (Visual Scanner / Sensor Boost)
	if (pawn->m_fMakeVisibleCurrent != 0.0f) return 1;
	if (pawn->r_nSensorAlertLevel != 0) return 1;

	// Scanner clause is decided from the viewer's own replicated scanner config,
	// NOT from ATgPawn::ScannerSeeStealthedPlayer: that native is unverified in
	// this binary, and the per-pawn range/FOV/LOS test already runs on the
	// scanner holder's client (LocalProcessScanner). Culling here hands that
	// client a pawn-less world, so the silhouette can never render — the reveal
	// must be given the actor and left to decide. Wallhack scanners (Targeting
	// System) don't set the see-stealthed flag, so they never count here.
	if (StealthVisibility::HoldsStealthScanner(viewer)) {
		LogScannerRevealOnce(pawn->r_nPawnId, viewer->r_nPawnId, viewer);
		return 1;
	}

	// Cloaked enemy, undetected, unrevealed: not relevant to THIS connection.
	return 0;
}
