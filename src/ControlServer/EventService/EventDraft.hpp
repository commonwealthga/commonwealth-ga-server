#pragma once
//
// EventDraft — PURE rules of a captain draft. No DB, no sessions, no asio, so
// the turn and permission logic can be unit-tested (tests/events/).
//
// Buckets: 0 = pool (unpicked), 1 / 2 = team, 3 = bench (sitting out).
//
#include <cstdint>
#include <vector>

namespace evd {

constexpr int kPool = 0;
constexpr int kBench = 3;

struct Player {
    int64_t user_id = 0;
    int     slot = kPool;       // bucket the player is in
    int     pick_seq = 0;
    bool    captain = false;    // holds their own team slot
};

enum class MoveError {
    None,
    NotAllowed,
    NotYourTurn,
    TeamFull,
    IsCaptain,
    NoCaptains,
    Invalid,
};

// Members of `slot`, captain included.
int TeamSize(const std::vector<Player>& players, int slot);

// Whose pick it is: 1 or 2, or 0 when nobody can pick (no candidates left in
// pool/bench, or both teams full). The team with fewer members picks, ties go
// to `first_pick_slot`; a full team is skipped. `team_cap` <= 0 = unlimited.
// Never blocks anything: it only answers "who is next", leftovers are fine.
int NextTurn(const std::vector<Player>& players, int first_pick_slot, int team_cap);

// May `actor` move `target_user` into `target_bucket`?
//   organizer     — any move except displacing a captain.
//   captain_slot  — 0 for a non-captain; 1/2 for a captain (needs `picking`).
// A captain picks (pool/bench -> own team) only on their turn, may bench pool
// players and own team members, may send own team members back to the pool,
// and never touches the other team. Moving to the bench costs no turn.
MoveError CheckMove(bool organizer, int captain_slot, bool picking,
                    const std::vector<Player>& players, int first_pick_slot,
                    int team_cap, int64_t target_user, int target_bucket);

const char* MoveErrorText(MoveError e);

// May the actor set the class of a player in `target_slot`? An organizer may for
// anyone, a captain only for their own team.
bool CanAssign(bool organizer, int captain_slot, int target_slot);

}  // namespace evd
