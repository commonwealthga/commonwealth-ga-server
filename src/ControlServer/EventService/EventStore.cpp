#include "src/ControlServer/EventService/EventStore.hpp"

#include <chrono>

#include "sqlite3.h"
#include "src/ControlServer/Database/Database.hpp"
#include "src/ControlServer/Logger.hpp"

namespace evs {
namespace {

// Tiny prepared-statement wrapper: bind in order, then Exec() or iterate rows.
class Stmt {
public:
    explicit Stmt(const char* sql) {
        sqlite3* db = Database::GetConnection();
        if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) {
            Logger::Log("event", "[event] prepare failed: %s (%s)\n", sqlite3_errmsg(db), sql);
            s_ = nullptr;
        }
    }
    ~Stmt() { if (s_) sqlite3_finalize(s_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    Stmt& I(int64_t v) { if (s_) sqlite3_bind_int64(s_, ++n_, v); return *this; }
    Stmt& T(const std::string& v) {
        if (s_) sqlite3_bind_text(s_, ++n_, v.c_str(), -1, SQLITE_TRANSIENT);
        return *this;
    }
    bool Row() { return s_ && sqlite3_step(s_) == SQLITE_ROW; }
    bool Exec() {
        if (!s_) return false;
        const int rc = sqlite3_step(s_);
        if (rc != SQLITE_DONE && rc != SQLITE_ROW)
            Logger::Log("event", "[event] step failed: %s\n", sqlite3_errmsg(Database::GetConnection()));
        return rc == SQLITE_DONE || rc == SQLITE_ROW;
    }
    int64_t CI(int c) const { return sqlite3_column_int64(s_, c); }
    std::string CT(int c) const {
        const unsigned char* t = sqlite3_column_text(s_, c);
        return t ? reinterpret_cast<const char*>(t) : std::string();
    }
    bool IsNull(int c) const { return sqlite3_column_type(s_, c) == SQLITE_NULL; }

private:
    sqlite3_stmt* s_ = nullptr;
    int n_ = 0;
};

constexpr const char* kEventCols =
    "id, token, kind, title, state, queue_id, creator_user_id, first_pick_slot, map_mode, "
    "pinned_map_game_id, next_map_index, rev, created_at, last_activity_at, "
    "last_game_ended_at, ended_at, ended_reason";

Event ReadEvent(const Stmt& s) {
    Event e;
    e.id = s.CI(0);
    e.token = s.CT(1);
    e.kind = s.CT(2);
    e.title = s.CT(3);
    e.state = s.CT(4);
    e.queue_id = (int)s.CI(5);
    e.creator_user_id = s.CI(6);
    e.first_pick_slot = (int)s.CI(7);
    e.map_mode = s.CT(8);
    e.pinned_map_game_id = s.IsNull(9) ? 0 : s.CI(9);
    e.next_map_index = (int)s.CI(10);
    e.rev = s.CI(11);
    e.created_at = s.CI(12);
    e.last_activity_at = s.CI(13);
    e.last_game_ended_at = s.CI(14);
    e.ended_at = s.CI(15);
    e.ended_reason = s.CT(16);
    return e;
}

}  // namespace

int64_t Now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::optional<Event> FindByToken(const std::string& token) {
    Stmt s((std::string("SELECT ") + kEventCols + " FROM ga_events WHERE token = ?").c_str());
    s.T(token);
    if (!s.Row()) return std::nullopt;
    return ReadEvent(s);
}

std::optional<Event> FindById(int64_t id) {
    Stmt s((std::string("SELECT ") + kEventCols + " FROM ga_events WHERE id = ?").c_str());
    s.I(id);
    if (!s.Row()) return std::nullopt;
    return ReadEvent(s);
}

std::vector<Event> ActiveEvents() {
    std::vector<Event> out;
    Stmt s((std::string("SELECT ") + kEventCols + " FROM ga_events WHERE state != 'ended'").c_str());
    while (s.Row()) out.push_back(ReadEvent(s));
    return out;
}

int CountActiveByCreator(int64_t user_id) {
    Stmt s("SELECT COUNT(*) FROM ga_events WHERE creator_user_id = ? AND state != 'ended'");
    s.I(user_id);
    return s.Row() ? (int)s.CI(0) : 0;
}

int64_t Create(const std::string& token, const std::string& title, int queue_id,
               int64_t creator_user_id) {
    const int64_t now = Now();
    {
        Stmt s("INSERT INTO ga_events (token, title, queue_id, creator_user_id, created_at, "
               "last_activity_at) VALUES (?, ?, ?, ?, ?, ?)");
        s.T(token).T(title).I(queue_id).I(creator_user_id).I(now).I(now);
        if (!s.Exec()) return 0;
    }
    auto e = FindByToken(token);
    if (!e) return 0;
    AddOrganizer(e->id, creator_user_id);
    return e->id;
}

std::vector<Signup> Signups(int64_t event_id) {
    std::vector<Signup> out;
    Stmt s("SELECT user_id, classes_mask, point_tank, paingunner, team_slot, pick_seq, signed_up_at, assigned_class "
           "FROM ga_event_signups WHERE event_id = ? ORDER BY signed_up_at, user_id");
    s.I(event_id);
    while (s.Row()) {
        Signup p;
        p.user_id = s.CI(0);
        p.classes_mask = (int)s.CI(1);
        p.point_tank = s.CI(2) != 0;
        p.paingunner = s.CI(3) != 0;
        p.slot = s.IsNull(4) ? 0 : (int)s.CI(4);
        p.pick_seq = (int)s.CI(5);
        p.signed_up_at = s.CI(6);
        p.assigned_class = (int)s.CI(7);
        out.push_back(p);
    }
    return out;
}

std::optional<Signup> SignupOf(int64_t event_id, int64_t user_id) {
    for (const auto& p : Signups(event_id))
        if (p.user_id == user_id) return p;
    return std::nullopt;
}

int64_t Captain(int64_t event_id, int slot) {
    Stmt s("SELECT user_id FROM ga_event_captains WHERE event_id = ? AND slot = ?");
    s.I(event_id).I(slot);
    return s.Row() ? s.CI(0) : 0;
}

std::vector<int64_t> Organizers(int64_t event_id) {
    std::vector<int64_t> out;
    Stmt s("SELECT user_id FROM ga_event_organizers WHERE event_id = ? ORDER BY rowid");
    s.I(event_id);
    while (s.Row()) out.push_back(s.CI(0));
    return out;
}

std::vector<int> Maps(int64_t event_id) {
    std::vector<int> out;
    Stmt s("SELECT map_game_id FROM ga_event_maps WHERE event_id = ? ORDER BY position");
    s.I(event_id);
    while (s.Row()) out.push_back((int)s.CI(0));
    return out;
}

std::vector<MatchRow> Matches(int64_t event_id) {
    std::vector<MatchRow> out;
    Stmt s("SELECT instance_id, map_game_id, started_at, ended_at FROM ga_event_matches "
           "WHERE event_id = ? ORDER BY started_at");
    s.I(event_id);
    while (s.Row()) out.push_back({s.CI(0), (int)s.CI(1), s.CI(2), s.CI(3)});
    return out;
}

int MaxPickSeq(int64_t event_id) {
    Stmt s("SELECT COALESCE(MAX(pick_seq), 0) FROM ga_event_signups WHERE event_id = ?");
    s.I(event_id);
    return s.Row() ? (int)s.CI(0) : 0;
}

void Touch(int64_t event_id) {
    Stmt s("UPDATE ga_events SET rev = rev + 1, last_activity_at = ? WHERE id = ?");
    s.I(Now()).I(event_id).Exec();
}

void BumpRev(int64_t event_id) {
    Stmt s("UPDATE ga_events SET rev = rev + 1 WHERE id = ?");
    s.I(event_id).Exec();
}

void TouchAllActive() {
    Stmt s("UPDATE ga_events SET rev = rev + 1 WHERE state != 'ended'");
    s.Exec();
}

void SetState(int64_t event_id, const std::string& state) {
    Stmt s("UPDATE ga_events SET state = ? WHERE id = ?");
    s.T(state).I(event_id).Exec();
}
void SetTitle(int64_t event_id, const std::string& title) {
    Stmt s("UPDATE ga_events SET title = ? WHERE id = ?");
    s.T(title).I(event_id).Exec();
}
void SetQueue(int64_t event_id, int queue_id) {
    Stmt s("UPDATE ga_events SET queue_id = ? WHERE id = ?");
    s.I(queue_id).I(event_id).Exec();
}
void SetFirstPick(int64_t event_id, int slot) {
    Stmt s("UPDATE ga_events SET first_pick_slot = ? WHERE id = ?");
    s.I(slot).I(event_id).Exec();
}
void SetMapMode(int64_t event_id, const std::string& mode) {
    Stmt s("UPDATE ga_events SET map_mode = ? WHERE id = ?");
    s.T(mode).I(event_id).Exec();
}
void SetPinnedMap(int64_t event_id, int64_t map_game_id) {
    Stmt s("UPDATE ga_events SET pinned_map_game_id = NULLIF(?, 0) WHERE id = ?");
    s.I(map_game_id).I(event_id).Exec();
}
void SetNextMapIndex(int64_t event_id, int index) {
    Stmt s("UPDATE ga_events SET next_map_index = ? WHERE id = ?");
    s.I(index).I(event_id).Exec();
}

void ReplaceMaps(int64_t event_id, const std::vector<int>& map_game_ids) {
    {
        Stmt s("DELETE FROM ga_event_maps WHERE event_id = ?");
        s.I(event_id).Exec();
    }
    int position = 0;
    for (int id : map_game_ids) {
        Stmt s("INSERT OR IGNORE INTO ga_event_maps (event_id, position, map_game_id) VALUES (?, ?, ?)");
        s.I(event_id).I(position++).I(id).Exec();
    }
}

void EndEvent(int64_t event_id, const std::string& reason) {
    Stmt s("UPDATE ga_events SET state = 'ended', ended_at = ?, ended_reason = ?, rev = rev + 1 "
           "WHERE id = ? AND state != 'ended'");
    s.I(Now()).T(reason).I(event_id).Exec();
}

void UpsertSignup(int64_t event_id, int64_t user_id, int classes_mask, bool point_tank,
                  bool paingunner) {
    Stmt s("INSERT INTO ga_event_signups (event_id, user_id, classes_mask, point_tank, paingunner, "
           "signed_up_at) VALUES (?, ?, ?, ?, ?, ?) "
           "ON CONFLICT(event_id, user_id) DO UPDATE SET classes_mask = excluded.classes_mask, "
           "point_tank = excluded.point_tank, paingunner = excluded.paingunner");
    s.I(event_id).I(user_id).I(classes_mask).I(point_tank ? 1 : 0).I(paingunner ? 1 : 0).I(Now()).Exec();
}

void SetSlot(int64_t event_id, int64_t user_id, int slot, int pick_seq) {
    // SET expressions see the old row, so team_slot here is the team being left.
    Stmt s("UPDATE ga_event_signups SET "
           "assigned_class = CASE WHEN team_slot IN (1, 2) AND team_slot IS NOT NULLIF(?, 0) "
           "THEN 0 ELSE assigned_class END, "
           "team_slot = NULLIF(?, 0), pick_seq = ? "
           "WHERE event_id = ? AND user_id = ?");
    s.I(slot).I(slot).I(pick_seq).I(event_id).I(user_id).Exec();
}

void SetAssignedClass(int64_t event_id, int64_t user_id, int assigned_class) {
    Stmt s("UPDATE ga_event_signups SET assigned_class = ? WHERE event_id = ? AND user_id = ?");
    s.I(assigned_class).I(event_id).I(user_id).Exec();
}

void DeleteSignup(int64_t event_id, int64_t user_id) {
    Stmt s("DELETE FROM ga_event_signups WHERE event_id = ? AND user_id = ?");
    s.I(event_id).I(user_id).Exec();
}

void SetCaptain(int64_t event_id, int slot, int64_t user_id) {
    Stmt s("INSERT OR REPLACE INTO ga_event_captains (event_id, slot, user_id) VALUES (?, ?, ?)");
    s.I(event_id).I(slot).I(user_id).Exec();
}

void ClearCaptains(int64_t event_id) {
    Stmt s("DELETE FROM ga_event_captains WHERE event_id = ?");
    s.I(event_id).Exec();
}

void ClearCaptain(int64_t event_id, int slot) {
    Stmt s("DELETE FROM ga_event_captains WHERE event_id = ? AND slot = ?");
    s.I(event_id).I(slot).Exec();
}

void AddOrganizer(int64_t event_id, int64_t user_id) {
    Stmt s("INSERT OR IGNORE INTO ga_event_organizers (event_id, user_id) VALUES (?, ?)");
    s.I(event_id).I(user_id).Exec();
}

void RemoveOrganizer(int64_t event_id, int64_t user_id) {
    Stmt s("DELETE FROM ga_event_organizers WHERE event_id = ? AND user_id = ?");
    s.I(event_id).I(user_id).Exec();
}

void AddMatch(int64_t event_id, int64_t instance_id, int map_game_id) {
    Stmt s("INSERT OR IGNORE INTO ga_event_matches (event_id, instance_id, map_game_id, started_at) "
           "VALUES (?, ?, ?, ?)");
    s.I(event_id).I(instance_id).I(map_game_id).I(Now()).Exec();
}

int64_t EndMatch(int64_t instance_id) {
    int64_t event_id = 0;
    {
        Stmt s("SELECT event_id FROM ga_event_matches WHERE instance_id = ? AND ended_at = 0");
        s.I(instance_id);
        if (s.Row()) event_id = s.CI(0);
    }
    if (event_id == 0) return 0;
    const int64_t now = Now();
    {
        Stmt s("UPDATE ga_event_matches SET ended_at = ? WHERE instance_id = ? AND ended_at = 0");
        s.I(now).I(instance_id).Exec();
    }
    {
        Stmt s("UPDATE ga_events SET last_game_ended_at = ? WHERE id = ?");
        s.I(now).I(event_id).Exec();
    }
    return event_id;
}

int64_t LatestUnfinishedStart(int64_t event_id) {
    Stmt s("SELECT COALESCE(MAX(started_at), 0) FROM ga_event_matches WHERE event_id = ? AND ended_at = 0");
    s.I(event_id);
    return s.Row() ? s.CI(0) : 0;
}

int64_t LatestStart(int64_t event_id) {
    Stmt s("SELECT COALESCE(MAX(started_at), 0) FROM ga_event_matches WHERE event_id = ?");
    s.I(event_id);
    return s.Row() ? s.CI(0) : 0;
}

Prefs GetPrefs(int64_t user_id) {
    Prefs p;
    Stmt s("SELECT classes_mask, point_tank, paingunner FROM ga_user_event_prefs WHERE user_id = ?");
    s.I(user_id);
    if (s.Row()) {
        p.classes_mask = (int)s.CI(0);
        p.point_tank = s.CI(1) != 0;
        p.paingunner = s.CI(2) != 0;
    }
    return p;
}

void SavePrefs(int64_t user_id, const Prefs& prefs) {
    Stmt s("INSERT INTO ga_user_event_prefs (user_id, classes_mask, point_tank, paingunner) "
           "VALUES (?, ?, ?, ?) ON CONFLICT(user_id) DO UPDATE SET classes_mask = excluded.classes_mask, "
           "point_tank = excluded.point_tank, paingunner = excluded.paingunner");
    s.I(user_id).I(prefs.classes_mask).I(prefs.point_tank ? 1 : 0).I(prefs.paingunner ? 1 : 0).Exec();
}

std::vector<std::pair<int64_t, int>> TeamMembershipsOf(int64_t user_id, int queue_id) {
    std::vector<std::pair<int64_t, int>> out;
    Stmt s("SELECT e.id, s.team_slot FROM ga_event_signups s JOIN ga_events e ON e.id = s.event_id "
           "WHERE s.user_id = ? AND e.state = 'picking' AND s.team_slot IN (1, 2) "
           "AND (? = 0 OR e.queue_id = ?) ORDER BY e.id");
    s.I(user_id).I(queue_id).I(queue_id);
    while (s.Row()) out.emplace_back(s.CI(0), (int)s.CI(1));
    return out;
}

std::vector<std::pair<int64_t, int>> CaptainEventsOf(int64_t user_id) {
    std::vector<std::pair<int64_t, int>> out;
    Stmt s("SELECT e.id, c.slot FROM ga_event_captains c JOIN ga_events e ON e.id = c.event_id "
           "WHERE c.user_id = ? AND e.state = 'picking' ORDER BY e.id");
    s.I(user_id);
    while (s.Row()) out.emplace_back(s.CI(0), (int)s.CI(1));
    return out;
}

std::vector<int64_t> ActiveEventsOfUser(int64_t user_id) {
    std::vector<int64_t> out;
    Stmt s("SELECT e.id FROM ga_event_signups s JOIN ga_events e ON e.id = s.event_id "
           "WHERE s.user_id = ? AND e.state != 'ended'");
    s.I(user_id);
    while (s.Row()) out.push_back(s.CI(0));
    return out;
}

bool IsEventMap(int64_t map_game_id) {
    Stmt s("SELECT 1 FROM map_game_info WHERE map_game_id = ? AND is_pvp = 1 "
           "AND gameplay_type_value_id != 1542");
    s.I(map_game_id);
    return s.Row();
}

bool UserExists(int64_t user_id) {
    Stmt s("SELECT 1 FROM ga_users WHERE id = ?");
    s.I(user_id);
    return s.Row();
}

std::vector<EventQueue> EventQueues() {
    std::vector<EventQueue> out;
    Stmt s("SELECT queue_id, name_msg_id, event_kind FROM ga_queues "
           "WHERE enabled = 1 AND event_kind IS NOT NULL ORDER BY sort_order, queue_id");
    while (s.Row()) out.push_back({(int)s.CI(0), (int)s.CI(1), s.CT(2)});
    return out;
}

std::optional<EventQueue> EventQueueOf(int queue_id) {
    for (const auto& q : EventQueues())
        if (q.queue_id == queue_id) return q;
    return std::nullopt;
}

}  // namespace evs
