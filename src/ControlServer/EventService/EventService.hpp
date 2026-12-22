#pragma once
//
// EventService — community captain-draft events.
//
// Source of truth for who is on which team in a website-managed event. The
// website reaches it through EventApi (loopback); the game reaches it through
// the hooks below. Everything that touches in-game state goes through
// TeamService / MatchmakingService — there is no parallel team model.
//
#include <asio.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "src/ControlServer/EventService/EventStore.hpp"
#include "src/ControlServer/MatchmakingService/Domain.hpp"

class EventService {
public:
    struct Result {
        bool        ok = true;
        int         status = 200;      // HTTP status when !ok
        std::string code;              // machine-readable
        std::string message;           // human-readable
        static Result Fail(int status, std::string code, std::string message) {
            Result r;
            r.ok = false;
            r.status = status;
            r.code = std::move(code);
            r.message = std::move(message);
            return r;
        }
    };

    struct SettingsPatch {
        std::optional<std::string>      title;
        std::optional<int>              queue_id;
        std::optional<std::string>      map_mode;
        std::optional<std::vector<int>> maps;
        std::optional<int64_t>          pin_map;     // 0 clears
        std::optional<int>              first_pick;  // 1 | 2
    };

    // Starts the expiry sweep. Call once, after the database and TeamService.
    static void Init(asio::io_context* io);

    // ---- Website operations (actor = ga_users.id, already authenticated) ----
    static Result Create(int64_t actor, const std::string& title, int queue_id, std::string& token_out);
    static Result Signup(const std::string& token, int64_t actor, int classes_mask, bool point_tank,
                         bool paingunner);
    static Result Withdraw(const std::string& token, int64_t actor, int64_t target);
    // Make `captain` the captain of team `slot` (1|2); 0 clears that slot.
    static Result SetCaptain(const std::string& token, int64_t actor, int slot, int64_t captain);
    static Result Move(const std::string& token, int64_t actor, int64_t target, int bucket);
    // `assigned_class` is one class bit; 0 clears it.
    static Result Assign(const std::string& token, int64_t actor, int64_t target, int assigned_class);
    static Result Reset(const std::string& token, int64_t actor, const std::string& what);
    static Result Settings(const std::string& token, int64_t actor, const SettingsPatch& patch);
    static Result Organizer(const std::string& token, int64_t actor, int64_t user, bool add);
    static Result End(const std::string& token, int64_t actor);

    // ---- Game hooks ----
    // The player has picked a character (login, or relog after a class switch):
    // put them back in their event team.
    static void OnPlayerSelected(int64_t user_id);
    // Disconnect / voluntary exit: only refreshes the website's online flags.
    static void OnPlayerLeft(const std::string& session_guid);
    // A player left (or was kicked from) their in-game team on purpose, still
    // logged in: a picked non-captain goes back to the pool on the site.
    static void OnLeftTeamInGame(const std::string& session_guid);
    // A captain's in-game invite is a draft pick. Returns a refusal line to show
    // the inviter (out of turn, full team, ...) or nullopt to let it proceed.
    static std::optional<std::string> CheckInvite(const std::string& inviter_guid,
                                                  const std::string& target_guid);
    static void OnInviteAccepted(const std::string& inviter_guid, const std::string& invitee_guid);

    // ---- Matchmaking hooks ----
    // Marks a queued party as an event side (event_id / event_side) when every
    // member sits on one team of a live event hosted on `queue_id`.
    static void StampParty(uint32_t queue_id, QueuedParty& party);
    // True when some member sits on a live event team for this queue but the
    // party as a whole is not one event side (e.g. a stranger in the team):
    // such a party must not queue, or it would be matched as a plain party.
    static bool IsMixedEventParty(uint32_t queue_id, const QueuedParty& party);
    // Next map for an event match (pinned map first, then rotation / random).
    static std::optional<MapModeSpec> ChooseMap(int64_t event_id);
    static void OnMatchSpawned(int64_t event_id, int64_t instance_id, const std::string& map_name);
    static void OnMatchEnded(int64_t instance_id);

    // ---- Helpers shared with EventApi ----
    static int  TeamCap(int queue_id);                    // 0 = unlimited
    static bool IsOrganizer(const evs::Event& ev, int64_t user_id);
    static int  CaptainSlotOf(const evs::Event& ev, int64_t user_id);   // 0 = not a captain
    static std::recursive_mutex& Mutex() { return mutex_; }

private:
    static void Sweep();
    static void ArmSweep();
    static void ReconcileSlot(const evs::Event& ev, int slot);
    static void Reconcile(const evs::Event& ev);
    static void KickFromGameTeam(const evs::Event& ev, int64_t user_id, int old_slot);
    // Everyone on a team (captains too when `include_captains`) back to the pool
    // and out of their in-game team.
    static void ReleaseTeams(const evs::Event& ev, bool include_captains);
    static void EnsureSignup(int64_t event_id, int64_t user_id);
    static bool InOtherLiveTeam(int64_t event_id, int64_t user_id);

    static std::recursive_mutex mutex_;
    static asio::io_context* io_ctx_;
    static std::shared_ptr<asio::steady_timer> sweep_timer_;
};
