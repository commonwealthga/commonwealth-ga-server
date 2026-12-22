#include "src/GameServer/TgGame/TgPawn_Character/SendMarshal/TgPawn_Character__SendMarshal.hpp"
#include "src/GameServer/IpDrv/ClientConnection/SendMarshal/ClientConnection__SendMarshal.hpp"
#include "src/GameServer/IpDrv/NetConnection/FlushNet/NetConnection__FlushNet.hpp"
#include "src/GameServer/Utils/ObjectClassCache/ObjectClassCache.hpp"

// Connection field offsets used by the inline-drain accounting below. See
// decompiled/Engine/UNetConnection/UNetConnection__BandwidthMechanics.md.
static constexpr int kConnQueuedBytesOffset    = 0x138;  // running bandwidth deficit
static constexpr int kConnMarshalChannelOffset = 0x4FB4; // UMarshalChannel*
static constexpr int kChannelConnectionOffset  = 0x3C;   // back-pointer to owning UNetConnection
static constexpr int kChannelFlagsOffset       = 0x40;   // channel flags byte
static constexpr uint8_t kChannelFlagClosing   = 0x02;   // bit 1: channel is closing
// UMarshalChannel::Tick vtable slot — +0x130 in bytes = slot 76 in pointer-sized
// indexing. See decompiled/Engine/UMarshalChannel/UMarshalChannel__Tick/.
static constexpr int kMarshalChannelTickSlot   = 0x130 / 4;

void __fastcall TgPawn_Character__SendMarshal::Call(
	ATgPawn_Character* Pawn, void* /*edx*/, void* Marshal)
{
	if (!Pawn || !Marshal || Pawn->s_nCharacterId <= 0) return;
	if (Pawn->bDeleteMe) return;

	// This is the shared sender for the engine's threshold flush and the direct
	// SendCombatMessage callers. The periodic flusher deliberately does not come through here:
	// it enqueues on the normal queue without this inline drain/flush workaround.
	// While crewing/hacking, the player's controller is on the bot, not on this body.
	const bool bCrewing = Pawn->r_bIsHacking && Pawn->s_HackedBot &&
		Pawn->s_HackedBot->r_ControlPawn == (ATgPawn*)Pawn;
	APawn* ControlledPawn = bCrewing ? (APawn*)Pawn->s_HackedBot : (APawn*)Pawn;
	AController* Controller = ControlledPawn->Controller;
	if (!Controller || Controller->bDeleteMe) return;
	// Only a PlayerController owns a client connection; AIController has no Player field.
	if (!ObjectClassCache::ClassNameContains(Controller, "PlayerController")) return;
	APlayerController* PC = (APlayerController*)Controller;
	UNetConnection* Connection = (UNetConnection*)PC->Player;
	if (!Connection || (uintptr_t)Connection < 0x10000) return;
	// Never deliver through a connection/controller that no longer belongs to this pawn.
	if (Connection->Actor != PC) return;
	if (PC->Pawn != ControlledPawn) return;

	void* MarshalChannel = *(void**)((char*)Connection + kConnMarshalChannelOffset);
	// Without a live channel the native enqueue is a no-op, so skip the drain and flush too.
	if (!MarshalChannel) return;
	if (*(void**)((char*)MarshalChannel + kChannelConnectionOffset) != (void*)Connection) return;
	if ((*(uint8_t*)((char*)MarshalChannel + kChannelFlagsOffset) & kChannelFlagClosing) != 0) return;

	// Enqueue into the marshal channel's outbound queue (chan+0xA8).
	ClientConnection__SendMarshal::CallOriginal(Connection, nullptr, Marshal);

	// Force-drain the marshal channel inline so the marshal we just enqueued
	// goes out in this call instead of waiting for a later connection tick after
	// actor replication has consumed the per-connection budget. UMarshalChannel::Tick
	// re-probes UChannel::IsReadyToSend after each bunch, and both probes reach
	// UNetConnection::IsNetReady with bSaturate=1 (push 1 at 0x109fa19d and
	// 0x109fa45b), which resets QueuedBytes to -BunchBytes and keeps draining
	// until the queue empties or the native 4999-byte cap is reached.
	//
	// That reset is why the saved QueuedBytes is restored verbatim after the
	// call and sent bytes are not delta-accounted: post-call QueuedBytes no
	// longer contains our temporary entry, and `post - fakeBank` would read as
	// ≈ +1B "sent bytes", permanently exhausting the budget and stalling actor
	// replication. The temporary bank keeps this historical workaround intact
	// for the threshold and direct-send callers; the periodic flusher does not
	// come through here (it only enqueues on the normal queue).
	//
	// Marshals are small (tens to hundreds of bytes), 200 KB/s grant is
	// huge, and the in-engine accounting was already fuzzy. Skipping the
	// cost accounting for marshals is a benign accuracy loss.
	//
	// Hook on IsReadyToSend was tried first and crashed (Detours-trampoline
	// interaction with the function's compact entry); doing the bypass at
	// the caller site avoids touching any engine function entry.
	{
		volatile int32_t* QueuedBytesPtr =
			(volatile int32_t*)((char*)Connection + kConnQueuedBytesOffset);
		constexpr int32_t kFakeBank = -1000000000; // 1 GB of headroom
		const int32_t QbOriginal = *QueuedBytesPtr;
		*QueuedBytesPtr = kFakeBank;

		typedef void(__thiscall* TickFn)(void*);
		TickFn Tick = (TickFn)((*(void***)MarshalChannel)[kMarshalChannelTickSlot]);
		Tick(MarshalChannel);

		*QueuedBytesPtr = QbOriginal;
	}

	NetConnection__FlushNet::CallOriginal(Connection);
}
