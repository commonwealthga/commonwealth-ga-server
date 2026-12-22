#include "src/GameServer/TgGame/_effect_core/BuffWindowTracking.hpp"
#include "src/GameServer/TgGame/_effect_core/EffectCredit.hpp"
#include "src/GameServer/Stats/MatchStats.hpp"
#include "src/Utils/Logger/Logger.hpp"
#include <cstdint>

namespace {

// The tuning table. offensive=true → credit damage the buffed pawn DEALS;
// false → credit damage the buffed pawn TAKES. See header for the rules.
struct TrackedBuff {
	int  effectGroupId;
	bool offensive;
};
constexpr TrackedBuff kTracked[] = {
	{ 10746, true  },   // Frenzy Wave      (+25 dmg/attack type, 10s)
	{ 10740, false },   // Protection Wave  (+10 Physical protection, 7s)
	{  8964, false },   // Protection Boost (+25 protection/attack type, 10s)
	// Group Heal Savior (+10 Phys +10% speed, 5s) — skill-sourced, but its
	// instance's source-device id resolves to the DELIVERING group heal
	// (verified instances 207/208), so damage-taken-under-savior lands on
	// the wave/grenade that applied it. Refresh rule (836): a second medic
	// re-triggering extends the FIRST medic's instance, so extension-window
	// damage credits the original caster — known, accepted bias.
	{ 16587, false },
};

constexpr int kTrackedCount = static_cast<int>(sizeof(kTracked) / sizeof(kTracked[0]));

constexpr bool TrackedIdsAreUnique() {
	for (int i = 0; i < kTrackedCount; i++) {
		for (int j = i + 1; j < kTrackedCount; j++) {
			if (kTracked[i].effectGroupId == kTracked[j].effectGroupId) return false;
		}
	}
	return true;
}
// A repeated id would make the single-polarity lookup below lossy.
static_assert(TrackedIdsAreUnique(), "kTracked effect group ids must be unique");

// Polarity values stored in the lookup table. kTrackedNone also marks an empty
// slot; real entries always carry kTrackedOffensive or kTrackedDefensive.
enum : uint8_t {
	kTrackedNone = 0,
	kTrackedOffensive = 1,
	kTrackedDefensive = 2,
};

// Open-addressed effect-group-id -> polarity table generated from kTracked, so
// the tuning table stays the single source of truth. The load factor is at
// most one half, so probing for an absent id always reaches an empty slot.
constexpr int kTrackedLookupSlots = 8;
static_assert(kTrackedCount * 2 <= kTrackedLookupSlots,
	"grow kTrackedLookupSlots alongside kTracked");

struct TrackedLookupSlot {
	int effectGroupId;
	uint8_t polarity;
};
struct TrackedPolarityTable {
	TrackedLookupSlot slots[kTrackedLookupSlots];
};

#if defined(__GNUC__) && !defined(__clang__)
#define TG_TRACKED_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define TG_TRACKED_ALWAYS_INLINE inline
#endif

static TG_TRACKED_ALWAYS_INLINE constexpr unsigned int TrackedGroupSlot(int effectGroupId) {
	const unsigned int id = static_cast<unsigned int>(effectGroupId);
	return (id ^ (id >> 4)) & static_cast<unsigned int>(kTrackedLookupSlots - 1);
}

constexpr TrackedPolarityTable BuildTrackedPolarityTable() {
	TrackedPolarityTable table{};
	for (int i = 0; i < kTrackedCount; i++) {
		unsigned int slot = TrackedGroupSlot(kTracked[i].effectGroupId);
		while (table.slots[slot].polarity != kTrackedNone) {
			slot = (slot + 1) & static_cast<unsigned int>(kTrackedLookupSlots - 1);
		}
		table.slots[slot].effectGroupId = kTracked[i].effectGroupId;
		table.slots[slot].polarity =
			kTracked[i].offensive ? kTrackedOffensive : kTrackedDefensive;
	}
	return table;
}
constexpr TrackedPolarityTable kTrackedPolarity = BuildTrackedPolarityTable();

// Returns kTrackedNone when the id is not in kTracked. always_inline keeps the
// probe in the caller's loop in translation units built without optimization.
static TG_TRACKED_ALWAYS_INLINE constexpr uint8_t TrackedPolarityOf(int effectGroupId) {
	unsigned int slot = TrackedGroupSlot(effectGroupId);
	for (;;) {
		const TrackedLookupSlot& entry = kTrackedPolarity.slots[slot];
		if (entry.polarity == kTrackedNone) return kTrackedNone;
		if (entry.effectGroupId == effectGroupId) return entry.polarity;
		slot = (slot + 1) & static_cast<unsigned int>(kTrackedLookupSlots - 1);
	}
}

#undef TG_TRACKED_ALWAYS_INLINE

// Scan `pawn`'s applied groups for tracked entries of the wanted polarity and
// credit `amount` to each match's caster + device.
void ScanAndCredit(ATgPawn* pawn, bool offensive, int amount) {
	if (!pawn || !pawn->r_EffectManager) return;
	ATgEffectManager* mgr = pawn->r_EffectManager;
	const uint8_t wantedPolarity = offensive ? kTrackedOffensive : kTrackedDefensive;

	for (int i = 0; i < mgr->s_AppliedEffectGroups.Count; i++) {
		UTgEffectGroup* g = mgr->s_AppliedEffectGroups.Data[i];
		// Null / small-int corruption guard, same as RemoveEffectGroupsByCategory.
		if (!g || reinterpret_cast<uintptr_t>(g) < 0x10000u) continue;

		const int groupId = g->m_nEffectGroupId;
		if (TrackedPolarityOf(groupId) != wantedPolarity) continue;

		ATgPawn* credit = EffectCredit::ResolveCreditPawn(g->m_Instigator);
		const int deviceId = EffectCredit::ResolveDeviceId(g, credit);
		if (Logger::IsChannelEnabled("devusage")) {
			Logger::Log("devusage",
				"[BUFF-WINDOW] egId=%d %s pawn=%p amount=%d credit=%p deviceId=%d\n",
				groupId, offensive ? "dealt" : "taken",
				(void*)pawn, amount, (void*)credit, deviceId);
		}
		MatchStats::OnBuffWindowDamage(credit, deviceId, offensive, amount);
	}
}

}  // namespace

namespace BuffWindowTracking {

void OnEnemyPawnDamage(ATgPawn* shooter, ATgPawn* victim, int amount) {
	// Effectiveness toggle checked HERE, not just inside MatchStats — with
	// recording off the applied-group scans shouldn't run at all, this
	// being the only per-bullet cost the effectiveness pass added.
	if (!MatchStats::EffectivenessEnabled()) return;
	if (amount <= 0) return;
	ScanAndCredit(shooter, /*offensive=*/true,  amount);
	ScanAndCredit(victim,  /*offensive=*/false, amount);
}

}  // namespace BuffWindowTracking
