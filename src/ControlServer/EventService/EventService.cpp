#include "src/ControlServer/EventService/EventService.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <random>

#include "src/ControlServer/EventService/EventDraft.hpp"
#include "src/ControlServer/ChatSession/ChatSession.hpp"
#include "src/ControlServer/Logger.hpp"
#include "src/ControlServer/MapGameInfo/MapGameInfo.hpp"
#include "src/ControlServer/MatchmakingService/MatchmakingService.hpp"
#include "src/ControlServer/PlayerSessionStore/PlayerSessionStore.hpp"
#include "src/ControlServer/TeamService/TeamService.hpp"
#include "src/ControlServer/TcpSession/TcpSession.hpp"

std::recursive_mutex EventService::mutex_;
asio::io_context* EventService::io_ctx_ = nullptr;
std::shared_ptr<asio::steady_timer> EventService::sweep_timer_;

namespace {

using Result = EventService::Result;

constexpr int kMaxActivePerCreator = 3;
constexpr size_t kMaxTitle = 60;
constexpr int64_t kExpireAfterGameSecs = 3600;            // 1 h after the last game
constexpr int64_t kExpireIdleSecs = 7 * 24 * 3600;        // 7 d with no game ever played
constexpr int64_t kStaleUnfinishedMatchSecs = 3 * 3600;   // a never-ended match stops counting

// Map choice applied only once the match really spawns (a failed pop keeps it).
struct PendingMap {
    bool consume_pin = false;
    bool advance = false;
    int next_index = 0;
};
std::map<int64_t, PendingMap> g_pending_map;   // guarded by EventService::mutex_

// Pull the event's queued parties out of matchmaking and tell their members.
void DequeueEventParties(int64_t event_id) {
    g_pending_map.erase(event_id);
    for (const auto& party : MatchmakingService::RemoveEventParties(event_id)) {
        for (const auto& m : party.members) {
            TcpSession::DeliverMatchQueueStatus(m.session_guid, 0, 0);
            TcpSession::DeliverTeamSystemMessage(m.session_guid, TeamService::MSG_LEFT_QUEUE, "");
        }
    }
}

std::string NewToken() {
    static const char kAlphabet[] = "abcdefghjkmnpqrstvwxyz23456789";
    static std::mt19937_64 rng{std::random_device{}()};
    std::string t;
    for (int i = 0; i < 10; ++i) t += kAlphabet[rng() % (sizeof(kAlphabet) - 1)];
    return t;
}

std::string Trimmed(std::string s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::vector<evd::Player> BuildPlayers(const evs::Event& ev) {
    const int64_t c1 = evs::Captain(ev.id, 1);
    const int64_t c2 = evs::Captain(ev.id, 2);
    std::vector<evd::Player> out;
    for (const auto& s : evs::Signups(ev.id)) {
        evd::Player p;
        p.user_id = s.user_id;
        p.slot = s.slot;
        p.pick_seq = s.pick_seq;
        p.captain = (s.user_id == c1 && s.slot == 1) || (s.user_id == c2 && s.slot == 2);
        out.push_back(p);
    }
    return out;
}

Result Missing() { return Result::Fail(404, "not_found", "That event doesn't exist."); }
Result Ended() { return Result::Fail(409, "ended", "That event has ended."); }
Result NotOrganizer() {
    return Result::Fail(403, "forbidden", "Only an organizer can do that.");
}

}  // namespace

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

int EventService::TeamCap(int queue_id) {
    const auto cfg = MatchmakingService::GetQueueConfig((uint32_t)queue_id);
    return cfg ? (int)cfg->max_players_per_side : 0;
}

bool EventService::IsOrganizer(const evs::Event& ev, int64_t user_id) {
    const auto orgs = evs::Organizers(ev.id);
    return std::find(orgs.begin(), orgs.end(), user_id) != orgs.end();
}

int EventService::CaptainSlotOf(const evs::Event& ev, int64_t user_id) {
    if (evs::Captain(ev.id, 1) == user_id) return 1;
    if (evs::Captain(ev.id, 2) == user_id) return 2;
    return 0;
}

void EventService::EnsureSignup(int64_t event_id, int64_t user_id) {
    if (evs::SignupOf(event_id, user_id)) return;
    const auto prefs = evs::GetPrefs(user_id);
    evs::UpsertSignup(event_id, user_id, prefs.classes_mask, prefs.point_tank, prefs.paingunner);
}

bool EventService::InOtherLiveTeam(int64_t event_id, int64_t user_id) {
    for (const auto& m : evs::TeamMembershipsOf(user_id, 0))
        if (m.first != event_id) return true;
    return false;
}

// ---------------------------------------------------------------------------
// In-game binding
// ---------------------------------------------------------------------------

void EventService::ReconcileSlot(const evs::Event& ev, int slot) {
    if (ev.state != "picking") return;
    const int64_t captain = evs::Captain(ev.id, slot);

    std::string leader_guid;
    std::vector<std::string> guids;
    for (const auto& s : evs::Signups(ev.id)) {
        if (s.slot != slot) continue;
        const auto sess = PlayerSessionStore::GetByUserId(s.user_id);
        if (!sess) continue;
        if (s.user_id == captain) {
            leader_guid = sess->session_guid;
            guids.insert(guids.begin(), sess->session_guid);
        } else {
            guids.push_back(sess->session_guid);
        }
    }
    if (guids.size() < 2) return;                 // a lone player has no team to form
    if (leader_guid.empty()) leader_guid = guids.front();
    TeamService::FormTeam(leader_guid, guids);
}

void EventService::Reconcile(const evs::Event& ev) {
    ReconcileSlot(ev, 1);
    ReconcileSlot(ev, 2);
}

void EventService::KickFromGameTeam(const evs::Event& ev, int64_t user_id, int old_slot) {
    if (old_slot != 1 && old_slot != 2) return;
    const auto sess = PlayerSessionStore::GetByUserId(user_id);
    if (!sess) return;
    const auto members = TeamService::GetTeamMemberGuids(sess->session_guid);
    if (members.size() < 2) return;
    // Only leave a team that really is this event team: some other member of the
    // slot must be in it. A player who joined an unrelated team is left alone.
    bool shared = false;
    for (const auto& s : evs::Signups(ev.id)) {
        if (s.slot != old_slot || s.user_id == user_id) continue;
        const auto other = PlayerSessionStore::GetByUserId(s.user_id);
        if (other && std::find(members.begin(), members.end(), other->session_guid) != members.end()) {
            shared = true;
            break;
        }
    }
    if (shared) TeamService::RemoveFromTeam(sess->session_guid);
}

void EventService::ReleaseTeams(const evs::Event& ev, bool include_captains) {
    std::vector<evs::Signup> moving;
    for (const auto& s : evs::Signups(ev.id)) {
        if (s.slot != 1 && s.slot != 2) continue;
        if (!include_captains && CaptainSlotOf(ev, s.user_id) == s.slot) continue;
        moving.push_back(s);
    }
    for (const auto& s : moving) KickFromGameTeam(ev, s.user_id, s.slot);
    for (const auto& s : moving) evs::SetSlot(ev.id, s.user_id, 0, 0);
}

// ---------------------------------------------------------------------------
// Website operations
// ---------------------------------------------------------------------------

EventService::Result EventService::Create(int64_t actor, const std::string& title_in, int queue_id,
                                          std::string& token_out) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (actor <= 0) return Result::Fail(403, "forbidden", "Sign in to create an event.");
    const auto queue = evs::EventQueueOf(queue_id);
    if (!queue) return Result::Fail(400, "bad_queue", "That queue can't host events.");
    if (evs::CountActiveByCreator(actor) >= kMaxActivePerCreator)
        return Result::Fail(409, "too_many", "You already have the maximum number of active events.");

    std::string title = Trimmed(title_in);
    if (title.size() > kMaxTitle) title.resize(kMaxTitle);
    if (title.empty()) title = "Event";

    for (int attempt = 0; attempt < 5; ++attempt) {
        const std::string token = NewToken();
        if (evs::FindByToken(token)) continue;
        const int64_t id = evs::Create(token, title, queue_id, actor);
        if (id == 0) break;
        token_out = token;
        Logger::Log("event", "[event] created #%lld token=%s queue=%d by user %lld\n",
            (long long)id, token.c_str(), queue_id, (long long)actor);
        return Result{};
    }
    return Result::Fail(500, "internal", "Could not create the event.");
}

EventService::Result EventService::Signup(const std::string& token, int64_t actor, int classes_mask,
                                          bool point_tank, bool paingunner) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (actor <= 0) return Result::Fail(403, "forbidden", "Sign in to join an event.");
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();

    classes_mask &= 0x0F;
    if (classes_mask == 0)
        return Result::Fail(400, "no_class", "Pick at least one class you are willing to play.");

    const auto current = evs::SignupOf(ev->id, actor);
    if (current && (current->slot == 1 || current->slot == 2) && !IsOrganizer(*ev, actor))
        return Result::Fail(409, "picked", "You've been picked; ask an organizer to change your signup.");

    evs::SavePrefs(actor, {classes_mask, point_tank, paingunner});
    evs::UpsertSignup(ev->id, actor, classes_mask, point_tank, paingunner);
    evs::Touch(ev->id);
    return Result{};
}

EventService::Result EventService::Withdraw(const std::string& token, int64_t actor, int64_t target) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (target != actor && !IsOrganizer(*ev, actor)) return NotOrganizer();

    const auto sup = evs::SignupOf(ev->id, target);
    if (!sup) return Result::Fail(404, "not_signed_up", "That player isn't signed up.");
    if (CaptainSlotOf(*ev, target) != 0)
        return Result::Fail(409, "is_captain", "A captain can't be removed; change the captains first.");
    if (target == actor && (sup->slot == 1 || sup->slot == 2))
        return Result::Fail(409, "picked", "You've been picked; ask an organizer to release you.");

    KickFromGameTeam(*ev, target, sup->slot);
    evs::DeleteSignup(ev->id, target);
    evs::Touch(ev->id);
    return Result{};
}

EventService::Result EventService::SetCaptain(const std::string& token, int64_t actor, int slot,
                                              int64_t captain) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (!IsOrganizer(*ev, actor)) return NotOrganizer();
    if (slot != 1 && slot != 2) return Result::Fail(400, "bad_slot", "Team 1 or team 2.");

    const int64_t previous = evs::Captain(ev->id, slot);
    if (captain == previous) return Result{};
    if (captain > 0) {
        if (!evs::UserExists(captain)) return Result::Fail(404, "no_such_user", "Unknown player.");
        if (evs::Captain(ev->id, 3 - slot) == captain)
            return Result::Fail(409, "already_captain", "That player already captains the other team.");
        if (InOtherLiveTeam(ev->id, captain))
            return Result::Fail(409, "other_event", "That player is on a team in another live event.");
    }

    // The old captain steps down to the pool; the team's members stay.
    if (previous > 0) {
        KickFromGameTeam(*ev, previous, slot);
        evs::SetSlot(ev->id, previous, 0, 0);
        evs::ClearCaptain(ev->id, slot);
    }
    if (captain > 0) {
        EnsureSignup(ev->id, captain);
        if (const auto sup = evs::SignupOf(ev->id, captain); sup && sup->slot != slot)
            KickFromGameTeam(*ev, captain, sup->slot);
        evs::SetCaptain(ev->id, slot, captain);
        evs::SetSlot(ev->id, captain, slot, 0);
    }
    const bool any = evs::Captain(ev->id, 1) != 0 || evs::Captain(ev->id, 2) != 0;
    evs::SetState(ev->id, any ? "picking" : "open");
    evs::Touch(ev->id);

    Logger::Log("event", "[event] #%lld team %d captain %lld -> %lld\n", (long long)ev->id, slot,
        (long long)previous, (long long)captain);
    if (const auto fresh = evs::FindById(ev->id)) ReconcileSlot(*fresh, slot);
    return Result{};
}

EventService::Result EventService::Move(const std::string& token, int64_t actor, int64_t target,
                                        int bucket) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();

    const auto players = BuildPlayers(*ev);
    const bool organizer = IsOrganizer(*ev, actor);
    const int captain_slot = CaptainSlotOf(*ev, actor);
    const auto err = evd::CheckMove(organizer, captain_slot, ev->state == "picking", players,
                                    ev->first_pick_slot, TeamCap(ev->queue_id), target, bucket);
    switch (err) {
        case evd::MoveError::None: break;
        case evd::MoveError::Invalid:
            return Result::Fail(404, "no_such_player", evd::MoveErrorText(err));
        case evd::MoveError::NotAllowed:
        case evd::MoveError::IsCaptain:
            return Result::Fail(403, "forbidden", evd::MoveErrorText(err));
        case evd::MoveError::NotYourTurn:
            return Result::Fail(409, "not_your_turn", evd::MoveErrorText(err));
        case evd::MoveError::TeamFull:
            return Result::Fail(409, "team_full", evd::MoveErrorText(err));
        case evd::MoveError::NoCaptains:
            return Result::Fail(409, "no_captains", evd::MoveErrorText(err));
    }

    const auto sup = evs::SignupOf(ev->id, target);
    if (!sup || sup->slot == bucket) return Result{};
    if ((bucket == 1 || bucket == 2) && InOtherLiveTeam(ev->id, target))
        return Result::Fail(409, "other_event", "That player is on a team in another live event.");

    const int old_slot = sup->slot;
    KickFromGameTeam(*ev, target, (old_slot != bucket) ? old_slot : 0);
    evs::SetSlot(ev->id, target, bucket, (bucket == 1 || bucket == 2) ? evs::MaxPickSeq(ev->id) + 1 : 0);
    evs::Touch(ev->id);
    if (bucket == 1 || bucket == 2) {
        if (const auto fresh = evs::FindById(ev->id)) ReconcileSlot(*fresh, bucket);
    }
    return Result{};
}

EventService::Result EventService::Assign(const std::string& token, int64_t actor, int64_t target,
                                          int assigned_class) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (assigned_class != 0 && assigned_class != 1 && assigned_class != 2 && assigned_class != 4 &&
        assigned_class != 8)
        return Result::Fail(400, "bad_class", "Unknown class.");

    const auto sup = evs::SignupOf(ev->id, target);
    if (!sup) return Result::Fail(404, "not_signed_up", "That player isn't signed up.");
    if (!evd::CanAssign(IsOrganizer(*ev, actor), CaptainSlotOf(*ev, actor), sup->slot))
        return Result::Fail(403, "forbidden", "Captains can set classes for their own team only.");

    if (sup->assigned_class == assigned_class) return Result{};
    evs::SetAssignedClass(ev->id, target, assigned_class);
    evs::Touch(ev->id);
    return Result{};
}

EventService::Result EventService::Reset(const std::string& token, int64_t actor,
                                         const std::string& what) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (!IsOrganizer(*ev, actor)) return NotOrganizer();

    if (what == "picks") {
        ReleaseTeams(*ev, false);
    } else if (what == "captains") {
        ReleaseTeams(*ev, true);
        evs::ClearCaptains(ev->id);
        evs::SetState(ev->id, "open");
    } else {
        return Result::Fail(400, "bad_reset", "Reset 'picks' or 'captains'.");
    }
    DequeueEventParties(ev->id);
    evs::Touch(ev->id);
    Logger::Log("event", "[event] #%lld reset %s\n", (long long)ev->id, what.c_str());
    return Result{};
}

EventService::Result EventService::Settings(const std::string& token, int64_t actor,
                                            const SettingsPatch& patch) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (!IsOrganizer(*ev, actor)) return NotOrganizer();

    if (patch.queue_id && !evs::EventQueueOf(*patch.queue_id))
        return Result::Fail(400, "bad_queue", "That queue can't host events.");
    if (patch.map_mode && *patch.map_mode != "rotation" && *patch.map_mode != "random")
        return Result::Fail(400, "bad_map_mode", "Map mode is 'rotation' or 'random'.");
    if (patch.first_pick && *patch.first_pick != 1 && *patch.first_pick != 2)
        return Result::Fail(400, "bad_first_pick", "First pick must be team 1 or team 2.");
    if (patch.maps) {
        if (patch.maps->size() > 100)
            return Result::Fail(400, "too_many_maps", "Too many maps selected.");
        for (int id : *patch.maps)
            if (!evs::IsEventMap(id))
                return Result::Fail(400, "bad_map", "One of the maps can't be used in events.");
    }
    const std::vector<int> final_maps = patch.maps ? *patch.maps : evs::Maps(ev->id);
    if (patch.pin_map && *patch.pin_map != 0 &&
        std::find(final_maps.begin(), final_maps.end(), (int)*patch.pin_map) == final_maps.end())
        return Result::Fail(400, "bad_pin", "Pin one of the selected maps.");

    if (patch.title) {
        std::string t = Trimmed(*patch.title);
        if (t.size() > kMaxTitle) t.resize(kMaxTitle);
        if (!t.empty()) evs::SetTitle(ev->id, t);
    }
    if (patch.queue_id) evs::SetQueue(ev->id, *patch.queue_id);
    if (patch.map_mode) evs::SetMapMode(ev->id, *patch.map_mode);
    if (patch.maps) {
        // Keep "next" on the same map when it survives the edit (reorder, add, remove).
        const auto old_maps = evs::Maps(ev->id);
        int keep = 0;
        if (!old_maps.empty()) {
            const int old_next = old_maps[ev->next_map_index % (int)old_maps.size()];
            const auto it = std::find(patch.maps->begin(), patch.maps->end(), old_next);
            if (it != patch.maps->end()) keep = (int)(it - patch.maps->begin());
        }
        evs::ReplaceMaps(ev->id, *patch.maps);
        evs::SetNextMapIndex(ev->id, keep);
        // A pin that is no longer on the list is dropped with it.
        if (ev->pinned_map_game_id != 0 &&
            std::find(patch.maps->begin(), patch.maps->end(), (int)ev->pinned_map_game_id) == patch.maps->end())
            evs::SetPinnedMap(ev->id, 0);
    }
    if (patch.pin_map) {
        const std::string mode = patch.map_mode ? *patch.map_mode : ev->map_mode;
        if (mode == "rotation") {
            // In list order, "play this next" moves the rotation to that spot.
            evs::SetPinnedMap(ev->id, 0);
            const auto it = std::find(final_maps.begin(), final_maps.end(), (int)*patch.pin_map);
            if (*patch.pin_map != 0 && it != final_maps.end())
                evs::SetNextMapIndex(ev->id, (int)(it - final_maps.begin()));
        } else {
            evs::SetPinnedMap(ev->id, *patch.pin_map);
        }
    }
    if (patch.first_pick) evs::SetFirstPick(ev->id, *patch.first_pick);
    evs::Touch(ev->id);
    return Result{};
}

EventService::Result EventService::Organizer(const std::string& token, int64_t actor, int64_t user,
                                             bool add) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Ended();
    if (!IsOrganizer(*ev, actor)) return NotOrganizer();
    if (!evs::UserExists(user)) return Result::Fail(404, "no_such_user", "Unknown player.");
    if (add) {
        evs::AddOrganizer(ev->id, user);
    } else {
        if (user == ev->creator_user_id)
            return Result::Fail(409, "is_creator", "The creator stays an organizer.");
        evs::RemoveOrganizer(ev->id, user);
    }
    evs::Touch(ev->id);
    return Result{};
}

EventService::Result EventService::End(const std::string& token, int64_t actor) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Missing();
    if (ev->state == "ended") return Result{};
    if (!IsOrganizer(*ev, actor)) return NotOrganizer();
    evs::EndEvent(ev->id, "organizer");
    DequeueEventParties(ev->id);
    Logger::Log("event", "[event] #%lld ended by user %lld\n", (long long)ev->id, (long long)actor);
    return Result{};
}

// ---------------------------------------------------------------------------
// Game hooks
// ---------------------------------------------------------------------------

void EventService::OnPlayerSelected(int64_t user_id) {
    if (user_id <= 0) return;
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (const int64_t event_id : evs::ActiveEventsOfUser(user_id)) {
        const auto ev = evs::FindById(event_id);
        if (!ev) continue;
        evs::BumpRev(event_id);                     // online flag changed
        const auto sup = evs::SignupOf(event_id, user_id);
        if (sup && (sup->slot == 1 || sup->slot == 2)) {
            Logger::Log("event", "[event] user %lld back online, rebinding to team %d of #%lld\n",
                (long long)user_id, sup->slot, (long long)event_id);
            ReconcileSlot(*ev, sup->slot);
        }
    }
}

void EventService::OnPlayerLeft(const std::string& session_guid) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto sess = PlayerSessionStore::GetByGuid(session_guid);
    if (!sess) {
        evs::TouchAllActive();
        return;
    }
    for (const int64_t event_id : evs::ActiveEventsOfUser(sess->user_id)) evs::BumpRev(event_id);
}

void EventService::OnLeftTeamInGame(const std::string& session_guid) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto sess = PlayerSessionStore::GetByGuid(session_guid);
    if (!sess) return;
    for (const int64_t event_id : evs::ActiveEventsOfUser(sess->user_id)) {
        const auto ev = evs::FindById(event_id);
        if (!ev || ev->state != "picking") continue;
        const auto sup = evs::SignupOf(event_id, sess->user_id);
        if (!sup || (sup->slot != 1 && sup->slot != 2)) continue;
        if (CaptainSlotOf(*ev, sess->user_id) == 0) {
            evs::SetSlot(event_id, sess->user_id, 0, 0);
            Logger::Log("event", "[event] user %lld left team %d in game, back to pool of #%lld\n",
                (long long)sess->user_id, sup->slot, (long long)event_id);
        }
        evs::Touch(event_id);
    }
}

std::optional<std::string> EventService::CheckInvite(const std::string& inviter_guid,
                                                     const std::string& target_guid) {
    const auto inviter = PlayerSessionStore::GetByGuid(inviter_guid);
    const auto target = PlayerSessionStore::GetByGuid(target_guid);
    if (!inviter || !target) return std::nullopt;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto caps = evs::CaptainEventsOf(inviter->user_id);
    if (caps.empty()) return std::nullopt;         // an ordinary invite
    const auto ev = evs::FindById(caps.front().first);
    if (!ev) return std::nullopt;
    const int slot = caps.front().second;

    if (InOtherLiveTeam(ev->id, target->user_id))
        return std::string("*** Event draft: that player is already on a team in another event. ***");

    auto players = BuildPlayers(*ev);
    const bool known = std::any_of(players.begin(), players.end(),
        [&](const evd::Player& p) { return p.user_id == target->user_id; });
    if (!known) players.push_back({target->user_id, evd::kPool, 0, false});

    const auto err = evd::CheckMove(IsOrganizer(*ev, inviter->user_id), slot, true, players,
                                    ev->first_pick_slot, TeamCap(ev->queue_id), target->user_id, slot);
    if (err == evd::MoveError::None) return std::nullopt;
    return std::string("*** Event draft: ") + evd::MoveErrorText(err) + ". ***";
}

void EventService::OnInviteAccepted(const std::string& inviter_guid, const std::string& invitee_guid) {
    const auto inviter = PlayerSessionStore::GetByGuid(inviter_guid);
    const auto invitee = PlayerSessionStore::GetByGuid(invitee_guid);
    if (!inviter || !invitee) return;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto caps = evs::CaptainEventsOf(inviter->user_id);
    if (caps.empty()) return;
    const auto ev = evs::FindById(caps.front().first);
    if (!ev) return;
    const int slot = caps.front().second;

    const auto existing = evs::SignupOf(ev->id, invitee->user_id);
    if (existing && existing->slot == slot) return;

    // Several invites can be outstanding at once: re-check turn and cap now.
    auto players = BuildPlayers(*ev);
    if (!existing) players.push_back({invitee->user_id, evd::kPool, 0, false});
    const auto err = evd::CheckMove(IsOrganizer(*ev, inviter->user_id), slot, true, players,
                                    ev->first_pick_slot, TeamCap(ev->queue_id), invitee->user_id, slot);
    if (err != evd::MoveError::None) {
        TeamService::RemoveFromTeam(invitee_guid);
        ChatSession::SystemMessageToGuid(inviter_guid,
            std::string("*** Event draft: ") + evd::MoveErrorText(err) + ". ***");
        return;
    }
    EnsureSignup(ev->id, invitee->user_id);
    evs::SetSlot(ev->id, invitee->user_id, slot, evs::MaxPickSeq(ev->id) + 1);
    evs::Touch(ev->id);
    Logger::Log("event", "[event] #%lld in-game invite: user %lld picked by captain of team %d\n",
        (long long)ev->id, (long long)invitee->user_id, slot);
}

// ---------------------------------------------------------------------------
// Matchmaking hooks
// ---------------------------------------------------------------------------

void EventService::StampParty(uint32_t queue_id, QueuedParty& party) {
    party.event_id = 0;
    party.event_side = 0;
    if (party.members.empty()) return;

    std::lock_guard<std::recursive_mutex> lock(mutex_);
    std::vector<std::pair<int64_t, int>> common;
    bool first = true;
    for (const auto& m : party.members) {
        if (m.user_id <= 0) return;
        const auto mine = evs::TeamMembershipsOf(m.user_id, (int)queue_id);
        if (first) {
            common = mine;
            first = false;
        } else {
            common.erase(std::remove_if(common.begin(), common.end(), [&](const auto& c) {
                return std::find(mine.begin(), mine.end(), c) == mine.end();
            }), common.end());
        }
        if (common.empty()) return;
    }
    party.event_id = common.front().first;
    party.event_side = common.front().second;
    Logger::Log("event", "[event] party %llu queues for event #%lld side %d\n",
        (unsigned long long)party.party_id, (long long)party.event_id, party.event_side);
}

bool EventService::IsMixedEventParty(uint32_t queue_id, const QueuedParty& party) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    QueuedParty probe = party;
    StampParty(queue_id, probe);
    if (probe.event_id != 0) return false;
    for (const auto& m : party.members)
        if (m.user_id > 0 && !evs::TeamMembershipsOf(m.user_id, (int)queue_id).empty()) return true;
    return false;
}

std::optional<MapModeSpec> EventService::ChooseMap(int64_t event_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto ev = evs::FindById(event_id);
    if (!ev || ev->state != "picking") return std::nullopt;   // ended: queue pool

    // The game mode string a pool entry uses wins over map_game_info.game_class
    // (they differ for some maps); fall back to the class.
    const auto qcfg = MatchmakingService::GetQueueConfig((uint32_t)ev->queue_id);
    auto spec_of = [&](int64_t map_game_id) -> std::optional<MapModeSpec> {
        const auto rec = MapGameInfo::LookupByMapGameId((uint32_t)map_game_id);
        if (!rec) return std::nullopt;
        if (qcfg)
            for (const auto& e : qcfg->map_pool)
                if (e.map_name == rec->map_name) return MapModeSpec{rec->map_name, e.game_mode};
        return MapModeSpec{rec->map_name, rec->game_class};
    };

    PendingMap pending;
    g_pending_map.erase(event_id);
    if (ev->pinned_map_game_id != 0) {
        if (const auto pinned = spec_of(ev->pinned_map_game_id)) {
            pending.consume_pin = true;
            g_pending_map[event_id] = pending;
            return pinned;
        }
        pending.consume_pin = true;                   // unusable pin: drop it on spawn
    }

    const auto maps = evs::Maps(event_id);
    if (maps.empty()) {
        if (pending.consume_pin) g_pending_map[event_id] = pending;
        return std::nullopt;                          // pool default
    }

    static std::mt19937 rng{std::random_device{}()};
    int index = 0;
    if (ev->map_mode == "random") {
        index = (int)(rng() % maps.size());
    } else {
        index = ev->next_map_index % (int)maps.size();
        pending.advance = true;
        pending.next_index = index + 1;
    }
    g_pending_map[event_id] = pending;
    return spec_of(maps[index]);
}

void EventService::OnMatchSpawned(int64_t event_id, int64_t instance_id, const std::string& map_name) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    int map_game_id = 0;
    if (const auto rec = MapGameInfo::LookupByName(map_name)) map_game_id = (int)rec->map_game_id;
    evs::AddMatch(event_id, instance_id, map_game_id);
    if (const auto it = g_pending_map.find(event_id); it != g_pending_map.end()) {
        if (it->second.consume_pin) evs::SetPinnedMap(event_id, 0);
        if (it->second.advance) evs::SetNextMapIndex(event_id, it->second.next_index);
        g_pending_map.erase(it);
    }
    evs::Touch(event_id);
    Logger::Log("event", "[event] #%lld match instance %lld on %s\n", (long long)event_id,
        (long long)instance_id, map_name.c_str());
}

void EventService::OnMatchEnded(int64_t instance_id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const int64_t event_id = evs::EndMatch(instance_id);
    if (event_id == 0) return;
    evs::Touch(event_id);
    Logger::Log("event", "[event] #%lld match instance %lld ended\n", (long long)event_id,
        (long long)instance_id);
}

// ---------------------------------------------------------------------------
// Expiry
// ---------------------------------------------------------------------------

void EventService::Init(asio::io_context* io) {
    io_ctx_ = io;
    if (!io_ctx_) return;
    Sweep();
    ArmSweep();
}

void EventService::ArmSweep() {
    if (!io_ctx_) return;
    sweep_timer_ = std::make_shared<asio::steady_timer>(*io_ctx_);
    sweep_timer_->expires_after(std::chrono::seconds(60));
    sweep_timer_->async_wait([](std::error_code ec) {
        if (ec) return;
        Sweep();
        ArmSweep();
    });
}

void EventService::Sweep() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const int64_t now = evs::Now();
    for (const auto& ev : evs::ActiveEvents()) {
        const int64_t running = evs::LatestUnfinishedStart(ev.id);
        if (running > 0 && now - running < kStaleUnfinishedMatchSecs) continue;   // game in progress

        const int64_t reference = std::max(ev.last_game_ended_at, evs::LatestStart(ev.id));
        const bool expired = reference > 0 ? (now - reference > kExpireAfterGameSecs)
                                           : (now - ev.last_activity_at > kExpireIdleSecs);
        if (!expired) continue;
        evs::EndEvent(ev.id, "expired");
        DequeueEventParties(ev.id);
        Logger::Log("event", "[event] #%lld expired\n", (long long)ev.id);
    }
}
