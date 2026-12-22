#include "src/GameServer/Combat/CombatMessageFlusher/CombatMessageFlusher.hpp"
#include "src/GameServer/Storage/ClientConnectionsData/ClientConnectionsData.hpp"
#include "src/GameServer/Misc/CMarshalObject/Create/CMarshalObject__Create.hpp"
#include "src/GameServer/Misc/CMarshal/Destroy/CMarshal__Destroy.hpp"
#include "src/GameServer/IpDrv/ClientConnection/SendMarshal/ClientConnection__SendMarshal.hpp"
#include "src/GameServer/Engine/World/GetWorldInfo/World__GetWorldInfo.hpp"
#include "src/GameServer/Globals.hpp"

#include <cstdint>

namespace {

// ─── Engine natives (called raw — no Detours wrapper needed) ──────────────
//
// FUN_109faeb0: void __thiscall(void* acc, void* marshal)
//   Serializes the accumulator into the marshal at offset 0x26 (opcode 0x9F,
//   field 0x71) via FUN_10938500(marshal, 0x71, payload, payloadSize), then
//   resets records_end and indices_end to their begin pointers. Destructive:
//   call only after the destination has been verified. No-op when empty.
typedef void (__thiscall *SerializeAccumulatorFn)(void* acc, void* marshal);
static const SerializeAccumulatorFn kSerializeAccumulator =
	(SerializeAccumulatorFn)0x109faeb0;

// Accumulator layout (FUN_109fbc80 enqueue / FUN_109f9bc0 threshold / FUN_109faeb0 serialize):
//   +0x08 / +0x0c  records buffer begin / end  (12-byte CombatRecord entries; threshold 21)
//   +0x18 / +0x1c  indices buffer begin / end  (1-byte indices; threshold 101)
constexpr int kAccRecordsBeginOffset = 0x08;
constexpr int kAccRecordsEndOffset   = 0x0c;
constexpr int kAccIndicesBeginOffset = 0x18;
constexpr int kAccIndicesEndOffset   = 0x1c;
constexpr uintptr_t kCombatRecordBytes = 12;
constexpr uintptr_t kMaxPendingRecords = 21;
constexpr uintptr_t kMaxPendingIndices = 101;

// Native connection/channel fields used by the send and readiness paths:
//   UPlayer::CurrentNetSpeed           +0x44   SDK UPlayer
//   UNetConnection::State              +0x74   UChannel__Close_raw treats 2 and 3 as open
//   UNetConnection::QueuedBytes        +0x138  signed deficit: negative = bank, positive = debt
//                                              UNetConnection__IsNetReady_raw @0x10c19f90
//   pending outbound bunch bit count   +0x2E0  same native: ready iff ceil(bits/8)+QueuedBytes < 1
//   UMarshalChannel*                   +0x4FB4 UClientConnection__SendMarshal_raw @0x1092d6b0
//   UMarshalChannel::Connection        +0x3C   UChannel__IsReadyToSend_raw @0x10d87e60
//   UMarshalChannel flags              +0x40   byte; bit 1 = closing (UMarshalChannel__Tick_raw @0x109fa110)
//   marshal-channel backlog: current package +0xA4; reliable queue entry count +0xB8
//     (queue header +0xA8, count at header+0x10 per MarshalQueue__Push_raw @0x109fcbb0);
//     unreliable queue entry count +0xCC (header +0xBC). UMarshalChannel__Tick_raw treats
//     the channel as having pending work when currentPackage != 0 or the two counts sum != 0.
constexpr int kConnStateOffset = 0x74;
constexpr int kConnQueuedBytesOffset = 0x138;
constexpr int kConnPendingBunchBitsOffset = 0x2E0;
constexpr int kConnMarshalChannelOffset = 0x4FB4;
constexpr int kChannelConnectionOffset = 0x3C;
constexpr int kChannelFlagsOffset = 0x40;
constexpr int kChannelCurrentPackageOffset = 0xA4;
constexpr int kChannelReliableEntryCountOffset = 0xB8;
constexpr int kChannelUnreliableEntryCountOffset = 0xCC;
constexpr uint8_t kChannelFlagClosing = 0x02;

// Minimum interval between periodic services of one pawn, in WorldInfo.TimeSeconds (5Hz).
constexpr float kFlushIntervalSeconds = 0.2f;
// A carried (denied) opportunity's movement headroom decays linearly to zero over this
// window; real credit is still required afterwards.
constexpr float kAgingWindowSeconds = kFlushIntervalSeconds;
// Conservative per-marshal wire overhead: marshal opcode/field framing (the engine
// emitter budgets ~0x20 bytes on its stack), the channel's 4-byte package size prefix
// and a share of the bunch header. Only used as headroom for the gate, never accounting.
constexpr int64_t kMarshalTransportOverheadBytes = 48;

struct PendingCombatRecords {
	void* accumulator = nullptr;
	uint32_t records = 0;
	uint32_t indices = 0;
};

// Reads the accumulator bounds without mutating it. Returns records == 0 when idle or
// when the layout fails a sanity check, so an unexpected accumulator is never serialized.
static PendingCombatRecords ReadPendingCombatRecords(const ATgPawn_Character* Pawn) {
	PendingCombatRecords pending;
	if (Pawn == nullptr) return pending;
	void* acc = reinterpret_cast<void*>(Pawn->s_pCombatMessages.Dummy);
	if (acc == nullptr) return pending;

	const uint8_t* p = static_cast<const uint8_t*>(acc);
	const uint8_t* recordsBegin = *reinterpret_cast<uint8_t* const*>(p + kAccRecordsBeginOffset);
	const uint8_t* recordsEnd   = *reinterpret_cast<uint8_t* const*>(p + kAccRecordsEndOffset);
	if (recordsBegin == nullptr || recordsEnd == nullptr || recordsEnd <= recordsBegin) return pending;
	const uintptr_t recordBytes = static_cast<uintptr_t>(recordsEnd - recordsBegin);
	if (recordBytes % kCombatRecordBytes != 0) return pending;
	const uintptr_t recordCount = recordBytes / kCombatRecordBytes;
	if (recordCount == 0 || recordCount > kMaxPendingRecords) return pending;

	uintptr_t indexCount = 0;
	const uint8_t* indicesBegin = *reinterpret_cast<uint8_t* const*>(p + kAccIndicesBeginOffset);
	const uint8_t* indicesEnd   = *reinterpret_cast<uint8_t* const*>(p + kAccIndicesEndOffset);
	if (indicesBegin != indicesEnd) {
		if (!indicesBegin || !indicesEnd || indicesEnd < indicesBegin) return pending;
		indexCount = static_cast<uintptr_t>(indicesEnd - indicesBegin);
	}
	if (indexCount > kMaxPendingIndices) return pending;

	pending.accumulator = acc;
	pending.records = static_cast<uint32_t>(recordCount);
	pending.indices = static_cast<uint32_t>(indexCount);
	return pending;
}

struct CombatDestination {
	ATgPawn_Character* pawn = nullptr;
	UNetConnection* connection = nullptr;
	void* marshalChannel = nullptr;
};

enum class DestinationState {
	Ready,   // same pawn life, live controller, open connection and usable marshal channel
	NotYet,  // same pawn life, but temporarily unowned or the channel is unavailable/closing
	Stale,   // destroyed, reassigned or closed: never route this pawn's work anywhere
};

// Same-life ownership chain: the registry's cd.Pawn must be the pawn of the connection's
// current controller, with both back-pointers intact. A live but unpossessed pawn (or a
// missing/closing channel) is a temporary same-life failure; a conflicting owner, dead
// pawn or closed connection is stale.
static DestinationState ResolveDestination(const ClientConnectionData& cd, int32_t connectionId, CombatDestination& out) {
	ATgPawn_Character* Pawn = cd.Pawn;
	if (Pawn == nullptr) return DestinationState::Stale;
	if (cd.bClosed) return DestinationState::Stale;
	if (Pawn->bDeleteMe) return DestinationState::Stale;

	UNetConnection* Connection = reinterpret_cast<UNetConnection*>(static_cast<intptr_t>(connectionId));
	if (Connection == nullptr || reinterpret_cast<uintptr_t>(Connection) < 0x10000) return DestinationState::Stale;
	const char* connBytes = reinterpret_cast<const char*>(Connection);
	const uint32_t connState = *reinterpret_cast<const uint32_t*>(connBytes + kConnStateOffset);
	if (connState != 2 && connState != 3) return DestinationState::Stale;

	APlayerController* PC = Connection->Actor;
	if (PC == nullptr || PC->bDeleteMe || PC->Player != static_cast<UPlayer*>(Connection)) {
		// The connection has no live controller bound. Only an unpossessed pawn can still
		// be a temporary same-life condition; a remaining owner means reassignment.
		if (Pawn->Controller == nullptr) return DestinationState::NotYet;
		return DestinationState::Stale;
	}
	// While crewing/hacking, PC drives the bot and the bot's AI holds the player's body.
	const bool bCrewing = Pawn->r_bIsHacking && PC->Pawn != nullptr &&
		PC->Pawn == static_cast<APawn*>(Pawn->s_HackedBot) &&
		Pawn->s_HackedBot->r_ControlPawn == static_cast<ATgPawn*>(Pawn);
	if (!bCrewing && PC->Pawn != static_cast<APawn*>(Pawn)) return DestinationState::Stale;
	if (Pawn->Controller == nullptr) return DestinationState::NotYet;
	if (!bCrewing && Pawn->Controller != static_cast<AController*>(PC)) return DestinationState::Stale;
	if (Pawn->s_nCharacterId <= 0 || Pawn->s_nCharacterId != cd.PlayerInfo.selected_character_id) return DestinationState::Stale;

	char* channelBytes = reinterpret_cast<char*>(*reinterpret_cast<void**>(reinterpret_cast<char*>(Connection) + kConnMarshalChannelOffset));
	if (channelBytes == nullptr) return DestinationState::NotYet;
	if (*reinterpret_cast<void**>(channelBytes + kChannelConnectionOffset) != static_cast<void*>(Connection)) return DestinationState::NotYet;
	const uint8_t channelFlags = *reinterpret_cast<const uint8_t*>(channelBytes + kChannelFlagsOffset);
	if ((channelFlags & kChannelFlagClosing) != 0) return DestinationState::NotYet;

	out.pawn = Pawn;
	out.connection = Connection;
	out.marshalChannel = channelBytes;
	return DestinationState::Ready;
}

struct ChannelBacklog {
	int32_t reliableEntries = 0;
	int32_t unreliableEntries = 0;
	bool packageInFlight = false;
	bool AnyPending() const { return packageInFlight || reliableEntries > 0 || unreliableEntries > 0; }
};

// The channel's own "nothing pending" predicate (UMarshalChannel__Tick_raw lines 35-36):
// anything in either outbound queue or a package partially drained counts as backlog.
// CPackage carries no combat/control tag in the verified layout, so this conservatively
// blocks periodic enqueues on any queued marshal, not only our own previous periodic one.
// That keeps other channel control traffic untouched and stops this path from stacking
// marshals behind a starved normal drain.
static ChannelBacklog ReadChannelBacklog(const void* marshalChannel) {
	const char* c = static_cast<const char*>(marshalChannel);
	const int32_t reliable = *reinterpret_cast<const int32_t*>(c + kChannelReliableEntryCountOffset);
	const int32_t unreliable = *reinterpret_cast<const int32_t*>(c + kChannelUnreliableEntryCountOffset);
	ChannelBacklog backlog;
	backlog.reliableEntries = reliable > 0 ? reliable : 0;
	backlog.unreliableEntries = unreliable > 0 ? unreliable : 0;
	backlog.packageInFlight = *reinterpret_cast<void* const*>(c + kChannelCurrentPackageOffset) != nullptr;
	return backlog;
}

struct ConnectionCredit {
	int64_t queuedBytes = 0;   // raw signed deficit: negative = bank, positive = debt
	int64_t pendingBytes = 0;  // bytes already waiting in the outbound bunch buffer
	int64_t slackBytes = 0;    // real credit left: -(queuedBytes + pendingBytes)
};

// Native readiness is ceil(BunchBits/8) + QueuedBytes < 1, i.e. slackBytes >= 0. The
// signed QueuedBytes is read as-is: negative leaves budget, positive is outstanding debt.
// Existing pending bunch bytes are part of the test and reduce the slack.
static ConnectionCredit ReadConnectionCredit(const UNetConnection* Connection) {
	const char* connBytes = reinterpret_cast<const char*>(Connection);
	const int32_t queued = *reinterpret_cast<const int32_t*>(connBytes + kConnQueuedBytesOffset);
	const int32_t pendingBitsRaw = *reinterpret_cast<const int32_t*>(connBytes + kConnPendingBunchBitsOffset);
	const int64_t pendingBits = pendingBitsRaw > 0 ? static_cast<int64_t>(pendingBitsRaw) : 0;

	ConnectionCredit credit;
	credit.queuedBytes = queued;
	credit.pendingBytes = (pendingBits + 7) / 8;
	credit.slackBytes = -(credit.queuedBytes + credit.pendingBytes);
	return credit;
}

// UNetConnection::Tick (0x10c1d430) banks at most two ticks of earned bytes.
// Invalid estimates fall back to native readiness, never invented credit.
static int64_t EstimateMaxBankBytes(const UNetConnection* Connection, float worldDeltaSeconds) {
	const int32_t rate = Connection->CurrentNetSpeed;   // UPlayer::CurrentNetSpeed (+0x44)
	if (rate <= 0) return 0;
	if (!(worldDeltaSeconds > 0.0f) || worldDeltaSeconds > 2.0f) return 0;
	const float allowedLag = 2.0f * (static_cast<float>(rate) * worldDeltaSeconds);
	if (!(allowedLag > 0.0f) || allowedLag >= 2000000000.0f) return 0;
	return static_cast<int64_t>(static_cast<int32_t>(allowedLag));
}

// Wire payload from CombatAcc__Serialize: u8 numRecords, u8 numIndices, records * 12,
// indices. Transport overhead is a headroom estimate only.
static int64_t EstimateMarshalBytes(const PendingCombatRecords& pending) {
	const int64_t payload = 2 + static_cast<int64_t>(pending.records) * kCombatRecordBytes + static_cast<int64_t>(pending.indices);
	return payload + kMarshalTransportOverheadBytes;
}

// Fresh opportunities must cover the marshal's estimated bytes plus roughly one tick's
// worth (half of the two-tick maximum bank) left for due movement. As a denied opportunity
// ages, the whole requirement decays linearly to zero; real credit is still required.
// Clamped to maxBank so a low-rate connection can still reach it once its bank fills.
static int64_t RequiredSlackBytes(int64_t marshalBytes, int64_t maxBankBytes, float overdueSeconds) {
	int64_t required = marshalBytes + maxBankBytes / 2;
	if (required > maxBankBytes) required = maxBankBytes;
	if (required <= 0) return 0;
	if (overdueSeconds <= 0.0f) return required;
	if (overdueSeconds >= kAgingWindowSeconds) return 0;
	const float remaining = 1.0f - (overdueSeconds / kAgingWindowSeconds);
	return static_cast<int64_t>(static_cast<float>(required) * remaining);
}

// Serializes once into a stack CMarshal and enqueues it on the normal marshal-channel
// outbound queue. UClientConnection::SendMarshal (0x1092d6b0) serializes the stack marshal
// into its own FArchive and enqueues that copy, so destroying the stack marshal right after
// matches the engine threshold path's lifetime. No fake budget, channel Tick or FlushNet.
static void SerializeAndEnqueueOnce(const PendingCombatRecords& pending, UNetConnection* Connection) {
	alignas(8) uint8_t MarshalStorage[0x80] = {};
	void* Marshal = MarshalStorage;
	CMarshalObject__Create::CallOriginal(Marshal);
	*(void**)Marshal = CMarshalObject__Create::CMarshal_vftable;

	kSerializeAccumulator(pending.accumulator, Marshal);

	ClientConnection__SendMarshal::CallOriginal(Connection, nullptr, Marshal);

	CMarshal__Destroy::CallOriginal(Marshal);
}

static AWorldInfo* GetWorldInfoSafe() {
	if (Globals::Get().GWorld == nullptr) return nullptr;
	return World__GetWorldInfo::CallOriginal((UWorld*)Globals::Get().GWorld, nullptr, 0);
}

}  // anonymous namespace

void CombatMessageFlusher::Tick() {
	AWorldInfo* WI = GetWorldInfoSafe();
	if (WI == nullptr) return;
	const float now = WI->TimeSeconds;
	const float worldDelta = WI->DeltaSeconds;

	for (auto& kv : GClientConnectionsData) {
		const int32_t connectionId = kv.first;
		auto& cd = kv.second;
		ATgPawn_Character* Pawn = cd.Pawn;

		auto& pacing = cd.combatPacing;
		if (pacing.registerGeneration != cd.PlayerInfo.register_generation) {
			pacing = {};
			pacing.registerGeneration = cd.PlayerInfo.register_generation;
		}

		// Same-life ownership + actual marshal channel; nothing is serialized until this
		// succeeds. Stale work is dropped without touching the (possibly foreign) pawn.
		CombatDestination dest;
		const DestinationState state = ResolveDestination(cd, connectionId, dest);
		if (state == DestinationState::Stale) {
			pacing.opportunityCarried = false;
			pacing.pawnId = 0;
			continue;
		}

		if (pacing.pawnId != Pawn->r_nPawnId) {
			pacing.pawnId = Pawn->r_nPawnId;
			pacing.opportunityCarried = false;
		}

		const PendingCombatRecords pending = ReadPendingCombatRecords(Pawn);
		if (pending.records == 0) {
			pacing.opportunityCarried = false;
			continue;
		}

		// A denied opportunity leaves s_fLastCombatMessageProcess untouched, so the pawn
		// stays due on every following tick and its carried age keeps growing.
		const float since = now - Pawn->s_fLastCombatMessageProcess;
		if (since >= 0.0f && since < kFlushIntervalSeconds) continue;

		if (!pacing.opportunityCarried || now < pacing.opportunityDueSince) {
			pacing.opportunityCarried = true;
			pacing.opportunityDueSince = now;
		}
		float overdue = now - pacing.opportunityDueSince;
		if (!(overdue > 0.0f)) overdue = 0.0f;

		if (state != DestinationState::Ready) {
			// Temporary same-life failure: keep pending records and carried age, retry later.
			continue;
		}

		// Never add to a channel that still holds undrained work: leave the records in the
		// accumulator so the engine's 21/101 threshold backstop can fire, and let a normal
		// (possibly delayed) drain empty the queue before this path enqueues again. If this
		// is our earlier marshal still queued, it stays tracked here until the channel drains.
		if (ReadChannelBacklog(dest.marshalChannel).AnyPending()) {
			continue;
		}

		const ConnectionCredit credit = ReadConnectionCredit(dest.connection);
		const int64_t maxBank = EstimateMaxBankBytes(dest.connection, worldDelta);
		const int64_t marshalBytes = EstimateMarshalBytes(pending);
		const int64_t required = RequiredSlackBytes(marshalBytes, maxBank, overdue);

		// Real credit only. Native readiness requires slack >= 0; fresh opportunities need
		// the decaying headroom on top of it. A denied flush keeps records and timestamp.
		if (credit.slackBytes < 0 || credit.slackBytes < required) {
			continue;
		}

		SerializeAndEnqueueOnce(pending, dest.connection);
		Pawn->s_fLastCombatMessageProcess = now;
		pacing.opportunityCarried = false;
	}
}
