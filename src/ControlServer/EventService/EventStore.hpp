#pragma once
//
// EventStore — SQLite access for community events (migration 178). Plain rows
// in and out; no sessions, no TeamService, no matchmaking. The rules live in
// EventDraft (pure) and the orchestration in EventService.
//
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace evs {

struct Event {
    int64_t     id = 0;
    std::string token;
    std::string kind;
    std::string title;
    std::string state;               // open | picking | ended
    int         queue_id = 0;
    int64_t     creator_user_id = 0;
    int         first_pick_slot = 1;
    std::string map_mode;            // rotation | random
    int64_t     pinned_map_game_id = 0;   // 0 = none
    int         next_map_index = 0;
    int64_t     rev = 1;
    int64_t     created_at = 0;
    int64_t     last_activity_at = 0;
    int64_t     last_game_ended_at = 0;
    int64_t     ended_at = 0;
    std::string ended_reason;
};

struct Signup {
    int64_t user_id = 0;
    int     classes_mask = 0;
    bool    point_tank = false;
    bool    paingunner = false;
    int     slot = 0;                // 0 pool, 1 / 2 team, 3 bench
    int     pick_seq = 0;
    int     assigned_class = 0;      // one class bit, 0 = none
    int64_t signed_up_at = 0;
};

struct MatchRow {
    int64_t instance_id = 0;
    int     map_game_id = 0;
    int64_t started_at = 0;
    int64_t ended_at = 0;
};

struct Prefs {
    int  classes_mask = 0;
    bool point_tank = false;
    bool paingunner = false;
};

struct EventQueue {
    int         queue_id = 0;
    int         name_msg_id = 0;
    std::string kind;
};

int64_t Now();

std::optional<Event> FindByToken(const std::string& token);
std::optional<Event> FindById(int64_t id);
std::vector<Event>   ActiveEvents();                  // state != 'ended'
int                  CountActiveByCreator(int64_t user_id);
int64_t              Create(const std::string& token, const std::string& title, int queue_id,
                            int64_t creator_user_id);

std::vector<Signup>  Signups(int64_t event_id);
std::optional<Signup> SignupOf(int64_t event_id, int64_t user_id);
// user_id of captain for slot 1 / 2 (0 = none).
int64_t              Captain(int64_t event_id, int slot);
std::vector<int64_t> Organizers(int64_t event_id);
std::vector<int>     Maps(int64_t event_id);
std::vector<MatchRow> Matches(int64_t event_id);
int                  MaxPickSeq(int64_t event_id);

// Event row mutations. Each bumps nothing; callers call Touch() once per op.
void Touch(int64_t event_id);                          // rev + 1, last_activity_at = now
void BumpRev(int64_t event_id);                        // rev + 1 only (not "activity")
void TouchAllActive();                                 // rev + 1 on every non-ended event
void SetState(int64_t event_id, const std::string& state);
void SetTitle(int64_t event_id, const std::string& title);
void SetQueue(int64_t event_id, int queue_id);
void SetFirstPick(int64_t event_id, int slot);
void SetMapMode(int64_t event_id, const std::string& mode);
void SetPinnedMap(int64_t event_id, int64_t map_game_id);   // 0 clears
void SetNextMapIndex(int64_t event_id, int index);
void ReplaceMaps(int64_t event_id, const std::vector<int>& map_game_ids);
void EndEvent(int64_t event_id, const std::string& reason);

void UpsertSignup(int64_t event_id, int64_t user_id, int classes_mask, bool point_tank,
                  bool paingunner);                   // keeps slot/pick_seq on update
void SetSlot(int64_t event_id, int64_t user_id, int slot, int pick_seq);   // leaving a team drops the assigned class
void SetAssignedClass(int64_t event_id, int64_t user_id, int assigned_class);
void DeleteSignup(int64_t event_id, int64_t user_id);
void SetCaptain(int64_t event_id, int slot, int64_t user_id);
void ClearCaptains(int64_t event_id);
void ClearCaptain(int64_t event_id, int slot);
void AddOrganizer(int64_t event_id, int64_t user_id);
void RemoveOrganizer(int64_t event_id, int64_t user_id);

void AddMatch(int64_t event_id, int64_t instance_id, int map_game_id);
// Stamps ended_at on the instance's event row; returns the event id (0 = not an event match).
int64_t EndMatch(int64_t instance_id);
// Latest start among unfinished matches, 0 if none unfinished / latest start overall in `started`.
int64_t LatestUnfinishedStart(int64_t event_id);
int64_t LatestStart(int64_t event_id);

Prefs GetPrefs(int64_t user_id);
void  SavePrefs(int64_t user_id, const Prefs& prefs);

// (event_id, slot) for every live ('picking') event where the user holds a team
// slot 1/2. queue_id 0 = any queue.
std::vector<std::pair<int64_t, int>> TeamMembershipsOf(int64_t user_id, int queue_id);
// (event_id, slot) for every live event where the user is a captain.
std::vector<std::pair<int64_t, int>> CaptainEventsOf(int64_t user_id);
// Every non-ended event the user has a signup in.
std::vector<int64_t> ActiveEventsOfUser(int64_t user_id);
// A PvP map an event may use (map_game_info.is_pvp, never Dome VR 1542).
bool IsEventMap(int64_t map_game_id);
bool UserExists(int64_t user_id);

std::vector<EventQueue> EventQueues();                 // enabled queues with event_kind set
std::optional<EventQueue> EventQueueOf(int queue_id);

}  // namespace evs
