#include "src/ControlServer/EventService/EventDraft.hpp"

namespace evd {

int TeamSize(const std::vector<Player>& players, int slot) {
    int n = 0;
    for (const auto& p : players)
        if (p.slot == slot) ++n;
    return n;
}

int NextTurn(const std::vector<Player>& players, int first_pick_slot, int team_cap) {
    int candidates = 0;
    for (const auto& p : players)
        if (p.slot == kPool || p.slot == kBench) ++candidates;
    if (candidates == 0) return 0;

    const int size1 = TeamSize(players, 1);
    const int size2 = TeamSize(players, 2);
    const bool full1 = team_cap > 0 && size1 >= team_cap;
    const bool full2 = team_cap > 0 && size2 >= team_cap;
    if (full1 && full2) return 0;
    if (full1) return 2;
    if (full2) return 1;
    if (size1 < size2) return 1;
    if (size2 < size1) return 2;
    return first_pick_slot == 2 ? 2 : 1;
}

MoveError CheckMove(bool organizer, int captain_slot, bool picking,
                    const std::vector<Player>& players, int first_pick_slot,
                    int team_cap, int64_t target_user, int target_bucket) {
    if (target_bucket < kPool || target_bucket > kBench) return MoveError::Invalid;

    const Player* target = nullptr;
    for (const auto& p : players)
        if (p.user_id == target_user) { target = &p; break; }
    if (!target) return MoveError::Invalid;

    if (target->slot == target_bucket) return MoveError::None;  // already there
    if (target->captain) return MoveError::IsCaptain;
    if ((target_bucket == 1 || target_bucket == 2) && !picking) return MoveError::NoCaptains;

    if (!organizer) {
        if (captain_slot != 1 && captain_slot != 2) return MoveError::NotAllowed;
        if (!picking) return MoveError::NotAllowed;
        const int from = target->slot;
        if (target_bucket == captain_slot) {
            if (from != kPool && from != kBench) return MoveError::NotAllowed;
            // Pick order is not enforced: captains are trusted to take turns.
        } else if (target_bucket == kBench) {
            if (from != kPool && from != captain_slot) return MoveError::NotAllowed;
        } else if (target_bucket == kPool) {
            if (from != captain_slot) return MoveError::NotAllowed;
        } else {
            return MoveError::NotAllowed;  // would touch the other team
        }
    }

    if ((target_bucket == 1 || target_bucket == 2) && team_cap > 0 &&
        TeamSize(players, target_bucket) >= team_cap)
        return MoveError::TeamFull;
    return MoveError::None;
}

bool CanAssign(bool organizer, int captain_slot, int target_slot) {
    if (organizer) return true;
    return (captain_slot == 1 || captain_slot == 2) && target_slot == captain_slot;
}

const char* MoveErrorText(MoveError e) {
    switch (e) {
        case MoveError::None:        return "";
        case MoveError::NotAllowed:  return "you can't make that move";
        case MoveError::NotYourTurn: return "it isn't your turn to pick";
        case MoveError::TeamFull:    return "that team is full";
        case MoveError::IsCaptain:   return "captains can't be moved; change the captains instead";
        case MoveError::NoCaptains:  return "captains haven't been chosen yet";
        case MoveError::Invalid:     return "unknown player or bucket";
    }
    return "invalid move";
}

}  // namespace evd
