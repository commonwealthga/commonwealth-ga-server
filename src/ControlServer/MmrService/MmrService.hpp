#pragma once
#include <mutex>
#include <string>

// Live MMR rating engines (design .planning/2026-07-12-mmr-engine-design.md).
// Three engines fold every concluded rated match, per (player, class):
//   wl   — pure win/loss Elo              -> ga_wl_mmr_history/_processed
//   perf — performance-adjusted Elo       -> ga_mmr_history/_processed
//   team — team-awarded Elo: every member
//          of a side moves by the same
//          number of points               -> ga_team_mmr_history/_processed
// cs_settings.active_mmr_engine ('wl'|'perf'|'team') selects which one
// downstream consumers (matchmaking, stats site) use.
//
// A match is rated when the queue it was spawned from has ga_queues.is_rated = 1
// (merc today). The map's is_pvp flag no longer decides that.
class MmrService {
public:
    // Fold every concluded, unprocessed rated match into all three engines, in
    // conclusion-time order. Called at startup (initial seed / self-heal)
    // and after every MSG_MISSION_ENDED outcome write.
    static void FoldUnprocessed();

    // Wipe all engines' history + watermarks and replay everything.
    // Returns a human-readable summary for the admin response.
    static std::string Reseed();

    static std::string GetActiveEngine();                 // "wl" | "perf" | "team"
    static bool SetActiveEngine(const std::string& engine);

    // Current rating for (user, queued class) from the ACTIVE engine's
    // history table; 1000.0 when unrated / unknown profile.
    static double GetCurrentRating(int64_t user_id, uint32_t profile_id);

private:
    static std::mutex mutex_;
};
