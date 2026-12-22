#pragma once

// Periodic service for the engine's per-pawn combat-message accumulator.
//
// TgPawn_Character::SendCombatMessage at 0x109dd9c0 only flushes when the
// accumulator reaches records>=21 OR indices>=101 (FUN_109f9bc0). Sparse damage
// events would otherwise sit in the accumulator indefinitely.
//
// Each Tick walks GClientConnectionsData and at most every 0.2 game seconds
// services the accumulator of each connection's *current* pawn. Before the
// accumulator is serialized (FUN_109faeb0 clears it), the destination must pass
// same-life ownership checks (registered cd.Pawn == connection's controller's
// current pawn, back-pointers intact), the connection's real marshal channel
// must be present and open, the channel must have no undrained outbound
// backlog (so this path never stacks work behind a starved drain), and the
// connection must have real outbound credit left after the bytes already
// pending in its bunch buffer. No fake budget, forced flush or channel-drain
// call is made for this path: the serialized marshal is only enqueued on the
// normal UMarshalChannel outbound queue through native
// UClientConnection::SendMarshal (0x1092d6b0), which copies it out of the
// stack marshal before that marshal is destroyed.
//
// A periodic opportunity that cannot be enqueued yet is carried forward per
// connection: pending records stay in the accumulator, the pawn's
// s_fLastCombatMessageProcess timestamp is not advanced, and the movement
// headroom requirement decays with the carried opportunity's age until only
// native readiness remains. The engine's separate threshold path and the
// shared pawn sender keep their own inline drain workaround; this service does
// not touch them.
class CombatMessageFlusher {
public:
	// Called once per GameEngine::Tick before the original engine tick.
	static void Tick();
};
