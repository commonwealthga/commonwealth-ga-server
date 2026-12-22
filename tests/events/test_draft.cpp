#include "../matchmaking/check.hpp"
#include "src/ControlServer/EventService/EventDraft.hpp"

using namespace evd;

namespace {
// Captains 1 (slot 1) and 2 (slot 2); `pool` extra players with ids 10...
std::vector<Player> Fixture(int pool) {
    std::vector<Player> v;
    v.push_back({1, 1, 0, true});
    v.push_back({2, 2, 0, true});
    for (int i = 0; i < pool; ++i) v.push_back({10 + i, kPool, 0, false});
    return v;
}
void Put(std::vector<Player>& v, int64_t id, int slot) {
    for (auto& p : v) if (p.user_id == id) p.slot = slot;
}
}  // namespace

TEST(draft_turn_alternates) {
    auto v = Fixture(4);
    CHECK_EQ(NextTurn(v, 1, 0), 1);
    Put(v, 10, 1);
    CHECK_EQ(NextTurn(v, 1, 0), 2);
    Put(v, 11, 2);
    CHECK_EQ(NextTurn(v, 1, 0), 1);
    CHECK_EQ(NextTurn(v, 2, 0), 2);   // tie follows first_pick
    auto w = Fixture(2);
    CHECK_EQ(NextTurn(w, 2, 0), 2);
}

TEST(draft_turn_skips_full_team) {
    auto v = Fixture(3);
    Put(v, 10, 1);              // team 1 = 2 members, team 2 = 1
    CHECK_EQ(NextTurn(v, 1, 2), 2);
    Put(v, 11, 2);              // both full at cap 2
    CHECK_EQ(NextTurn(v, 1, 2), 0);
}

TEST(draft_odd_headcount_turn_none_when_pool_empty) {
    auto v = Fixture(3);
    Put(v, 10, 1); Put(v, 11, 2);
    CHECK_EQ(NextTurn(v, 1, 0), 1);   // one left: still pickable
    Put(v, 12, kBench);               // benched candidate stays pickable
    CHECK_EQ(NextTurn(v, 1, 0), 1);
    Put(v, 12, 1);
    CHECK_EQ(NextTurn(v, 1, 0), 0);   // nobody left; nothing blocks
}

TEST(draft_captain_pick_order_is_not_enforced) {
    auto v = Fixture(2);
    CHECK(CheckMove(false, 2, true, v, 1, 0, 10, 2) == MoveError::None);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, 1) == MoveError::None);
}

TEST(draft_captain_cannot_touch_other_team) {
    auto v = Fixture(2);
    Put(v, 10, 2);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, kBench) == MoveError::NotAllowed);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, kPool) == MoveError::NotAllowed);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, 1) == MoveError::NotAllowed);
}

TEST(draft_captain_bench_no_turn_cost) {
    auto v = Fixture(2);
    CHECK(CheckMove(false, 2, true, v, 1, 0, 10, kBench) == MoveError::None);  // not their turn
    Put(v, 10, 1);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, kBench) == MoveError::None);  // own member
    CHECK(CheckMove(false, 1, true, v, 1, 0, 10, kPool) == MoveError::None);
}

TEST(draft_organizer_overrides_turn) {
    auto v = Fixture(2);
    CHECK(CheckMove(true, 0, true, v, 1, 0, 10, 2) == MoveError::None);
    Put(v, 10, 2);
    CHECK(CheckMove(true, 0, true, v, 1, 0, 10, kBench) == MoveError::None);
}

TEST(draft_cannot_move_captain) {
    auto v = Fixture(1);
    CHECK(CheckMove(true, 0, true, v, 1, 0, 1, kBench) == MoveError::IsCaptain);
    CHECK(CheckMove(false, 1, true, v, 1, 0, 2, kBench) == MoveError::IsCaptain);
}

TEST(draft_open_state_only_pool_bench) {
    auto v = Fixture(1);
    CHECK(CheckMove(true, 0, false, v, 1, 0, 10, 1) == MoveError::NoCaptains);
    CHECK(CheckMove(true, 0, false, v, 1, 0, 10, kBench) == MoveError::None);
    CHECK(CheckMove(false, 0, false, v, 1, 0, 10, kBench) == MoveError::NotAllowed);
}

TEST(draft_team_full_rejected) {
    auto v = Fixture(2);
    CHECK(CheckMove(true, 0, true, v, 1, 1, 10, 1) == MoveError::TeamFull);  // cap 1: captain only
}

TEST(draft_assign_organizer_anyone_captain_own_team) {
    CHECK(CanAssign(true, 0, kPool));
    CHECK(CanAssign(true, 0, 2));
    CHECK(CanAssign(false, 1, 1));
    CHECK(!CanAssign(false, 1, 2));
    CHECK(!CanAssign(false, 1, kPool));
    CHECK(!CanAssign(false, 0, kPool));
}
