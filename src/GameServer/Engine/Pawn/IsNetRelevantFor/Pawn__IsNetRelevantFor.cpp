#include "src/GameServer/Engine/Pawn/IsNetRelevantFor/Pawn__IsNetRelevantFor.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/GameServer/Utils/StealthVisibility/StealthVisibility.hpp"
#include "src/Utils/Logger/Logger.hpp"
#include <cstring>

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

// AActor::IsRelevancyOwnerFor(ReplicatedActor, ActorOwner, ConnectionActor)
int __fastcall CrewedBotIsRelevancyOwnerFor(ATgPawn* Bot, void* /*edx*/, AActor* /*Replicated*/,
                                            AActor* ActorOwner, AActor* /*ConnectionActor*/) {
	if (ActorOwner == (AActor*)Bot) return 1;
	return Bot->r_bIsHacked && Bot->r_ControlPawn != nullptr &&
		ActorOwner == (AActor*)Bot->r_ControlPawn;
}

// Accepts only a tiny leaf that reads [esp+8] (ActorOwner) and pops three arguments.
bool LooksLikeIsRelevancyOwnerFor(const uint8_t* fn) {
	bool readsOwner = false;
	for (int i = 0; i < 24; ++i) {
		if (fn[i] == 0xC2 && fn[i + 1] == 0x0C && fn[i + 2] == 0x00) return readsOwner;
		if (fn[i] == 0xE8 || fn[i] == 0xE9 || fn[i] == 0xC3 || fn[i] == 0xCC) return false;
		if (fn[i] == 0x24 && fn[i + 1] == 0x08) readsOwner = true;
	}
	return false;
}
}  // namespace

void Pawn__IsNetRelevantFor::EnableDriverRelevancy(ATgPawn* Bot) {
	if (Bot == nullptr) return;
	void** vtable = *(void***)Bot;
	static std::unordered_set<void**> s_seen;
	if (!s_seen.insert(vtable).second) return;

	// IsRelevancyOwnerFor is declared directly after IsNetRelevantFor in AActor.
	constexpr int kMaxSlot = 400;
	int slot = -1;
	for (int i = 0; i < kMaxSlot; ++i) {
		if (vtable[i] == (void*)0x10C283A0) { slot = i + 1; break; }
	}
	if (slot < 0) {
		Logger::Log("crew_respawn", "driver relevancy: IsNetRelevantFor slot not found, not patched\n");
		return;
	}
	const uint8_t* fn = (const uint8_t*)vtable[slot];
	const bool ok = LooksLikeIsRelevancyOwnerFor(fn);
	Logger::Log("crew_respawn",
		"driver relevancy: slot=%d fn=%p patched=%d bytes=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
		slot, (const void*)fn, (int)ok, fn[0], fn[1], fn[2], fn[3], fn[4], fn[5], fn[6], fn[7],
		fn[8], fn[9], fn[10], fn[11], fn[12], fn[13], fn[14], fn[15]);
	if (!ok) return;

	DWORD oldProtect;
	if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) return;
	vtable[slot] = (void*)&CrewedBotIsRelevancyOwnerFor;
	VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &oldProtect);
}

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
	// A crewing player's body is held by the bot's AI; keep it relevant to its own player.
	if (pawn == nullptr && Pawn != nullptr && RealViewer != nullptr &&
	    ObjectClassCache::ClassNameContains((UObject*)Pawn, "TgPawn") &&
	    ObjectClassCache::ClassNameContains((UObject*)RealViewer, "PlayerController")) {
		ATgPawn* body = (ATgPawn*)Pawn;
		if (body->r_bIsHacking && body->s_HackedBot != nullptr &&
		    ((APlayerController*)RealViewer)->Pawn == (APawn*)body->s_HackedBot) return 1;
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
