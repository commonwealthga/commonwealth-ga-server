#include "src/GameServer/Engine/ActorChannel/ReplicateActor/ActorChannel__ReplicateActor.hpp"
#include "src/GameServer/Cosmetics/BrokenSuitSwap.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"
#include "src/GameServer/Utils/StealthVisibility/StealthVisibility.hpp"
#include "src/GameServer/Storage/ClientConnectionsData/ClientConnectionsData.hpp"

#include <cstring>

// Jetpack-trail cosmetics that pollute other players' screens. We hide these
// from every NON-owner connection; the owner keeps seeing their own trail.
// Values are JetpackTrailId (= the equipped game item_id, asm_data_set_items
// item_type 1612; resolved via asm_data_set_msg_translations):
//   7515 = Trail - Rings, 7523 = Trail - Fireworks, 7640 = Trail - Golden Spiral
static inline bool IsSuppressedTrail(int trailId) {
	return trailId == 7515 || trailId == 7523 || trailId == 7640;
}

// UActorChannel field offsets for THIS binary. NOT the stock UE3 layout: the
// 0x10d8c070 decompile shows two throttle fields at +0x68/+0x6C inserted ahead
// of World/Actor, shifting them +0x08 from stock. Verified against the
// decompile (+0x74 is the pointer passed to GetName and whose +0xB4 flags are
// the bNetDirty/bNetOwner bits; +0x3C is used as Connection -> +0x70 NetDriver,
// +0xBC PackageMap). UActorChannel/UNetConnection are opaque blobs in the SDK,
// so these can't be expressed as named fields.
static constexpr unsigned kOff_Channel_Connection = 0x3C;  // UChannel::Connection (UNetConnection*)
static constexpr unsigned kOff_Channel_Actor      = 0x74;  // UActorChannel::Actor (AActor*)

// UActorChannel::ReplicateActor at 0x10d8c070 keeps the actor-memory image it
// last serialized to this connection in a byte shadow: Recent.Data at +0x160,
// Recent.Num at +0x164. A property is copied from actor+offset into the shadow
// only after it was written, so shadow bytes are positions the client already
// has. Num == 0 makes the native pass use the CDO fallback instead. The first
// dword of OpenPacketId (+0x4C) is -1 until the open bunch has been sent.
static constexpr unsigned kOff_Channel_RecentData    = 0x160;
static constexpr unsigned kOff_Channel_RecentNum     = 0x164;
static constexpr unsigned kOff_Channel_OpenPacketId  = 0x4C;
static constexpr int      kFreshChannelOpenPacketId  = -1;

// AActor::Location as laid out in the same shadow (Engine_classes.h AActor).
static constexpr unsigned kOff_Actor_Location = 0x54;

namespace {

// ── Stealth position freeze ─────────────────────────────────────────────────
//
// A surviving/open actor channel can still receive a replication pass for an
// enemy connection even while the wearer is stealthed and hidden from that
// viewer (relevance may cull it, but not always). Such a hidden pass must not
// emit movement. The channel's own shadow is the only authorized baseline: it
// holds exactly the fields this connection was last sent, including positions
// presented during a reveal. The shadow lives and dies with the channel, so
// nothing is shared across viewers and nothing outlives the pawn.
//
// A channel that has never sent its initial transform has no valid baseline, so
// the pass is dropped instead of sending the hidden transform or inventing one.

bool IsPlayerControlled(ATgPawn* p) {
	AController* c = p->Controller;
	return c != nullptr && ObjectClassCache::ClassNameContains((UObject*)c, "PlayerController");
}

// Mirrors ATgPawn::ShouldUpdateStealthedFor (the client's own body-hide
// predicate) plus our server-side sensor/scanner clauses: true == this viewer
// must not see the stealthed wearer. The scanner clause MUST match
// Pawn__IsNetRelevantFor (same StealthVisibility predicate): a viewer the
// relevance hook keeps the pawn for must also get its true position, or the
// reveal renders a pawn frozen at a stale location.
bool HiddenFromViewer(ATgPawn* wearer, ATgPawn* viewer) {
	if (viewer == nullptr) return false;
	if (!wearer->IsEnemy((AActor*)viewer)) return false;
	if (wearer->m_fMakeVisibleCurrent != 0.0f) return false;    // damage/scanner reveal
	if (wearer->r_nSensorAlertLevel != 0) return false;         // deployable-sensor reveal
	if (StealthVisibility::HoldsStealthScanner(viewer)) return false; // personal scanner
	return true;
}

ATgPawn* ViewerPawnForConnection(void* conn) {
	if (conn == nullptr) return nullptr;
	auto it = GClientConnectionsData.find((int32_t)(intptr_t)conn);
	if (it == GClientConnectionsData.end()) return nullptr;
	return it->second.Pawn;
}

// Returns this channel's shadow only when it belongs to `actor`, the channel is
// past its fresh state, and the shadow holds real bytes rather than the CDO gap.
bool RecentActorShadow(const void* channel, const AActor* actor,
                       const unsigned char*& data, int& num) {
	data = nullptr;
	num = 0;
	if (channel == nullptr || actor == nullptr) return false;
	if (*(AActor* const*)((const char*)channel + kOff_Channel_Actor) != actor) return false;
	if (*(const int*)((const char*)channel + kOff_Channel_OpenPacketId) == kFreshChannelOpenPacketId) return false;
	const unsigned char* recent =
		*(const unsigned char* const*)((const char*)channel + kOff_Channel_RecentData);
	const int count = *(const int*)((const char*)channel + kOff_Channel_RecentNum);
	if (recent == nullptr || count <= 0) return false;
	data = recent;
	num = count;
	return true;
}

bool ShadowCovers(int numBytes, unsigned offset, unsigned size) {
	if (numBytes <= 0) return false;
	return offset <= (unsigned)numBytes && size <= (unsigned)numBytes - offset;
}

// Temporarily stops a hidden pawn's movement replication and mirrors the one
// position the channel itself last serialized, so the native pass writes no
// location delta for this viewer while non-movement replication keeps running.
// bReplicateMovement is restored and the real location put back afterwards.
struct HiddenMovement {
	ATgPawn* pawn = nullptr;
	bool savedReplicateMovement = false;
	FVector savedLocation{};

	bool Begin(ATgPawn* p, const void* channel) {
		const unsigned char* recent = nullptr;
		int recentNum = 0;
		if (!RecentActorShadow(channel, p, recent, recentNum)) return false;
		if (!ShadowCovers(recentNum, kOff_Actor_Location, sizeof(FVector))) return false;

		savedReplicateMovement = p->bReplicateMovement != 0;
		p->bReplicateMovement = 0;

		savedLocation = p->Location;
		std::memcpy(&p->Location, recent + kOff_Actor_Location, sizeof(FVector));
		pawn = p;
		return true;
	}

	void Restore() {
		if (pawn == nullptr) return;
		pawn->Location = savedLocation;
		pawn->bReplicateMovement = savedReplicateMovement ? 1 : 0;
		pawn = nullptr;
	}
};

}  // namespace

void __fastcall ActorChannel__ReplicateActor::Call(void* Channel, void* edx) {
	AActor* actor = *(AActor**)((char*)Channel + kOff_Channel_Actor);

	// r_CustomCharacterAssembly lives on player character pawns AND their PRIs
	// (the PRI mirror drives the client's UpdateCharacterAssetRefs preloading —
	// per-viewer cosmetic swaps must cover both or the viewer still preloads
	// the hidden cosmetic's assets). Bail cheaply for every other actor/channel
	// (the overwhelming common case on this path).
	FCustomCharacterAssembly* assembly = nullptr;
	AController* ownerCtrl = nullptr;
	ATgPawn_Character* pawn = nullptr;
	int wearerProfileId = 0;  // r_nProfileId of the wearer — picks the class-default body for "hide" swaps
	bool wearerIsBot = false; // mission-dressed bots are exempt from the suit-pref swaps
	if (actor) {
		if (ObjectClassCache::ClassNameContains((UObject*)actor, "TgPawn_Character")) {
			pawn = (ATgPawn_Character*)actor;
			assembly = &pawn->r_CustomCharacterAssembly;
			ownerCtrl = pawn->Controller;
			wearerProfileId = pawn->r_nProfileId;
			wearerIsBot = pawn->r_bIsBot != 0;
		} else if (ObjectClassCache::ClassNameContains((UObject*)actor, "TgRepInfo_Player")) {
			auto* pri = (ATgRepInfo_Player*)actor;
			assembly = &pri->r_CustomCharacterAssembly;
			ownerCtrl = (AController*)pri->Owner;  // PRI's Owner is its controller
			wearerProfileId = pri->r_nProfileId;
			wearerIsBot = pri->bBot != 0;  // SpawnBotById stamps bBot on bot PRIs
		}
	}

	void* conn = *(void**)((char*)Channel + kOff_Channel_Connection);

	if (!assembly) {
		CallOriginal(Channel, edx);
		return;
	}

	// Ownership test mirrors the engine's own bNetOwner logic inside
	// ReplicateActor: this connection owns the actor iff the controlling
	// PlayerController's Player (its UNetConnection) IS this channel's
	// Connection. Guarded on a real PlayerController so bot AIControllers
	// (no Player field) never get dereferenced.
	bool isOwner = false;
	if (conn && ownerCtrl &&
	    ObjectClassCache::ClassNameContains((UObject*)ownerCtrl, "PlayerController")) {
		UPlayer* ownerConn = ((APlayerController*)ownerCtrl)->Player;
		isOwner = (ownerConn && (void*)ownerConn == conn);
	}

	// Both swaps below present altered values to this one connection only,
	// then restore the real values before the next connection's pass / any UC
	// read. The assembly re-replicates to a connection as a delta only when it
	// actually changes, so the swap costs nothing per tick in steady state.
	bool trailSuppressed = false;
	int savedTrail = 0;
	bool suitSwapped = false;
	BrokenSuitSwap::SavedFields savedSuit;

	if (!isOwner) {
		// Suppressed jetpack trails: hidden from every non-owner connection
		// (pawn only — the trail renders off the pawn's copy; a bot flaunting
		// one is simply hidden from everyone).
		if (pawn && IsSuppressedTrail(assembly->JetpackTrailId)) {
			savedTrail = assembly->JetpackTrailId;
			assembly->JetpackTrailId = 0;
			trailSuppressed = true;
		}
		// Broken-suit replacement for viewers who disabled them. Cheap
		// mapped-cosmetic check first — the pref lookup only runs for actors
		// actually wearing a mapped cosmetic.
	}

	// Hide-all ("-toggleallsuits 0") outranks the broken-suit swap map, but
	// never applies to the viewer's OWN pawn/PRI — nobody wants to look naked
	// themselves (own broken suits still fall through to the swap branch).
	// Mission-dressed BOTS (the Agenderp) are exempt from both prefs: their
	// cosmetics are authored spectacle, always replicated as-is. Cheap
	// field/table checks first — the per-connection pref lookup only runs for
	// actors actually wearing something.
	if (!wearerIsBot) {
		if (!isOwner &&
			BrokenSuitSwap::HasAnyCosmetic(*assembly) &&
			BrokenSuitSwap::ViewerHidesAllSuits(conn)) {
			suitSwapped = BrokenSuitSwap::HideAll(*assembly, wearerProfileId, savedSuit);
		} else if (BrokenSuitSwap::HasMappedCosmetic(*assembly) &&
			BrokenSuitSwap::ViewerHidesBrokenSuits(conn)) {
			suitSwapped = BrokenSuitSwap::ApplyReplacements(*assembly, wearerProfileId, savedSuit);
		}
	}

	// ── Stealth position freeze (pawn actor only) ──────────────────────────
	// On an established channel stop movement replication and mirror the
	// location the channel itself last serialized, so the native pass writes no
	// position delta for a hidden viewer. Without that baseline the pass is
	// dropped entirely: the fresh-channel open path always sends the transform,
	// and a hidden pass must not.
	bool hiddenPassDropped = false;
	HiddenMovement hiddenMovement;
	if (pawn != nullptr && pawn->r_bIsStealthed && IsPlayerControlled((ATgPawn*)pawn)) {
		ATgPawn* wearer = (ATgPawn*)pawn;
		ATgPawn* viewer = ViewerPawnForConnection(conn);
		if (viewer != nullptr && HiddenFromViewer(wearer, viewer)) {
			if (!hiddenMovement.Begin(wearer, Channel)) {
				hiddenPassDropped = true;
			}
		}
	}

	if (!hiddenPassDropped) CallOriginal(Channel, edx);

	hiddenMovement.Restore();
	if (trailSuppressed) assembly->JetpackTrailId = savedTrail;
	if (suitSwapped) BrokenSuitSwap::RestoreAssembly(*assembly, savedSuit);
}
