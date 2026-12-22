#include "src/ControlServer/IpcServer/IpcServer.hpp"
#include "src/ControlServer/EventService/EventService.hpp"
#include "src/ControlServer/IpcServer/SocketFramePipe.hpp"
#include "src/ControlServer/Logger.hpp"
#include "src/ControlServer/InstanceRegistry/InstanceRegistry.hpp"
#include "src/ControlServer/NodeControl/NodeControl.hpp"
#include "src/ControlServer/NodeData/PlayerBundle.hpp"
#include "src/ControlServer/NodeLink/NodeMessages.hpp"
#include "src/ControlServer/NodeRegistry/NodeRegistry.hpp"
#include "src/ControlServer/TcpSession/TcpSession.hpp"
#include "src/Shared/IpcProtocol.hpp"
#include "src/Shared/IpcFraming.hpp"
#include "lib/nlohmann/json.hpp"
#include <chrono>
#include <memory>
#include <array>
#include <vector>
#include <deque>
#include <string>
#include "src/ControlServer/MatchmakingService/MatchmakingService.hpp"
#include "src/ControlServer/MmrService/MmrService.hpp"
#include "src/ControlServer/MatchmakingService/RoleWeightedSplit.hpp"
#include "src/ControlServer/ChatSession/ChatCommand.hpp"
#include "src/ControlServer/Database/Database.hpp"
#include "src/ControlServer/SpectatorOverlay/SpectatorOverlayState.hpp"
#include "src/ControlServer/SpectatorOverlay/MissionProgressState.hpp"
#include "src/ControlServer/SpectatorOverlay/OverlayIdCatalog.hpp"
#include "src/ControlServer/OpenWorldTravel/OpenWorldTravel.hpp"
#include <ctime>
#include <unordered_set>

namespace {

bool StopNonHomeInstanceIfEmpty(int64_t instance_id, const char* reason) {
    if (instance_id == 0) {
        return false;
    }

    auto inst = InstanceRegistry::GetInstanceById(instance_id);
    if (!inst || inst->is_home_map || inst->state == "STOPPED") {
        return false;
    }

    const int active_players = InstanceRegistry::GetActivePlayerCount(instance_id);
    if (active_players != 0) {
        return false;
    }

    Logger::Log("ipc",
        "[IpcServer] Stopping empty non-home instance=%lld reason=%s\n",
        (long long)instance_id, reason ? reason : "unspecified");
    NodeControl::Stop(*inst, reason ? reason : "empty non-home instance");
    InstanceRegistry::MarkStopped(instance_id);
    SpectatorOverlayState::ClearInstance(instance_id);
    MissionProgressState::ClearInstance(instance_id);
    return true;
}

// ── Device-stats write coalescing ──────────────────────────────────────────
// A game instance's periodic device-stats flush arrives as one IPC message
// per row — a couple of hundred of them, back to back, for a full PvP
// instance. Writing each on arrival meant a couple of hundred separate
// autocommit transactions on the control server's single io_context thread,
// which is the same thread serving every TcpSession, ChatSession, IPC
// connection and matchmaking timer. Nothing else got serviced until the
// burst drained.
//
// Instead: accumulate rows and post one flush. asio runs posted handlers
// after the currently-ready ones, so the whole burst lands in a single
// transaction and the io thread stays responsive between messages.
std::vector<Database::MatchDeviceStatsRow> g_pendingDeviceStats;
bool g_deviceStatsFlushScheduled = false;
asio::io_context* g_ipcIo = nullptr;

void QueueDeviceStatsRow(const Database::MatchDeviceStatsRow& row) {
    g_pendingDeviceStats.push_back(row);

    // No io_context (shouldn't happen once the server is constructed) —
    // fall back to writing straight through rather than dropping the row.
    if (g_ipcIo == nullptr) {
        Database::UpsertMatchDeviceStatsBatch(g_pendingDeviceStats);
        g_pendingDeviceStats.clear();
        return;
    }
    if (g_deviceStatsFlushScheduled) return;
    g_deviceStatsFlushScheduled = true;
    asio::post(*g_ipcIo, [] {
        g_deviceStatsFlushScheduled = false;
        if (g_pendingDeviceStats.empty()) return;
        std::vector<Database::MatchDeviceStatsRow> batch;
        batch.swap(g_pendingDeviceStats);
        Database::UpsertMatchDeviceStatsBatch(batch);
        Logger::Log("matchstats", "[IpcServer] device-stats batch: %zu row(s)\n",
            batch.size());
    });
}

} // namespace

// ---------------------------------------------------------------------------
// IpcSession -- handles a single game instance connection (server side)
// ---------------------------------------------------------------------------

class IpcSession : public std::enable_shared_from_this<IpcSession> {
public:
    // The pipe is whatever moves bytes for this instance: a loopback socket
    // for a locally spawned process, a node-link stream in phase 1.
    explicit IpcSession(std::shared_ptr<FramePipe> pipe)
        : pipe_(std::move(pipe)), write_in_progress_(false),
          instance_id_(0), validated_(false) {}

    void start() {
        do_read_header();
    }

private:
    // ── Read pipeline ───────────────────────────────────────────────────────

    void do_read_header() {
        auto self = shared_from_this();
        pipe_->ReadSome(
            header_buf_, 4,
            [this, self](const asio::error_code& ec, std::size_t /*bytes*/) {
                if (ec) {
                    // EOF on header read is the normal close for short-lived
                    // admin clients (e.g. dashboard /api/players/online poll)
                    // that send one ADMIN_ACTION and disconnect. Validated
                    // game-instance disconnects are still announced by
                    // on_disconnect(). Only log non-EOF errors here.
                    if (ec != asio::error::eof) {
                        Logger::Log("ipc", "[IpcServer] Read header error: %s\n",
                            ec.message().c_str());
                    }
                    on_disconnect();
                    return;
                }

                uint32_t len =
                      (static_cast<uint32_t>(header_buf_[0])      )
                    | (static_cast<uint32_t>(header_buf_[1]) <<  8)
                    | (static_cast<uint32_t>(header_buf_[2]) << 16)
                    | (static_cast<uint32_t>(header_buf_[3]) << 24);

                do_read_body(len);
            }
        );
    }

    void do_read_body(uint32_t len) {
        body_buf_.resize(len);
        auto self = shared_from_this();
        pipe_->ReadSome(
            body_buf_.data(), len,
            [this, self](const asio::error_code& ec, std::size_t /*bytes*/) {
                if (ec) {
                    // EOF mid-body is rare but harmless if a client tore the
                    // socket down between header and body; symmetric with the
                    // header-EOF suppression above.
                    if (ec != asio::error::eof) {
                        Logger::Log("ipc", "[IpcServer] Read body error: %s\n",
                            ec.message().c_str());
                    }
                    on_disconnect();
                    return;
                }

                dispatch(std::string(body_buf_.begin(), body_buf_.end()));
                do_read_header();
            }
        );
    }

    // ── Disconnect cleanup ──────────────────────────────────────────────────

    void on_disconnect() {
        if (instance_id_ != 0) {
            {
                std::lock_guard<std::mutex> lock(sessions_mutex_);
                g_sessions.erase(instance_id_);
            }
            // Orphan safety net: if this instance had a DRAFTING successor
            // that was waiting for MSG_MISSION_ENDED, the parent just died
            // without firing it. Promote the successor so the matchmaker
            // can use it as a normal queue match (instead of leaving it
            // stuck in DRAFTING forever).
            int64_t promoted = InstanceRegistry::PromoteSuccessor(instance_id_);
            if (promoted != 0) {
                Logger::Log("ipc", "[IpcServer] Instance %lld died — orphan-promoted successor %lld DRAFTING→READY\n",
                    (long long)instance_id_, (long long)promoted);
            }
            // If a pending match still exists for this instance, the instance
            // died before delivering INSTANCE_READY (crash during startup).
            // Cancel the match and unstick the players — without this they
            // get coalesced into the dead instance on every subsequent queue
            // join and never receive a MATCH_INVITATION.
            MatchmakingService::DiscardPendingMatchForDeadInstance(
                instance_id_, "instance disconnected before INSTANCE_READY");
            InstanceRegistry::MarkStopped(instance_id_);
            SpectatorOverlayState::ClearInstance(instance_id_);
            MissionProgressState::ClearInstance(instance_id_);
            Logger::Log("ipc", "[IpcServer] Instance %lld disconnected, marked STOPPED\n",
                (long long)instance_id_);
        }
    }

    // ── Dispatch ────────────────────────────────────────────────────────────

    void dispatch(const std::string& json_msg) {
        auto j = nlohmann::json::parse(json_msg, nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/true);
        if (j.is_discarded()) {
            Logger::Log("ipc", "[IpcServer] Malformed JSON from game instance\n");
            return;
        }

        std::string type = j.value("type", "");

        if (type == IpcProtocol::MSG_INSTANCE_HELLO) {
            int64_t inst_id = j.value("instance_id", (int64_t)0);
            // Effective match seed reported by the DLL. When the row had none
            // (ad-hoc/manual spawn, or an older control server) this is the
            // value to remember; when it disagrees with what we passed, the
            // DLL's value is authoritative — it's the one the rollout used.
            const uint64_t reported_seed =
                (uint64_t)j.value("match_seed", (unsigned long long)0);
            const int reported_scheme = j.value("seed_scheme", 0);
            // Which DLL build the instance is running. Nodes get their DLL
            // replaced without restarting the control server, so this is the only
            // place a per-instance DLL version is visible.
            const std::string dll_version = j.value("dll_version", std::string());
            const std::string dll_commit  = j.value("dll_commit", std::string());
            if (!dll_version.empty()) {
                Logger::Log("ipc", "[IpcServer] instance %lld runs DLL %s (%s)\n",
                    (long long)inst_id, dll_version.c_str(),
                    dll_commit.empty() ? "?" : dll_commit.c_str());
            }

            if (reported_seed != 0 && inst_id != 0) {
                const uint64_t stored = InstanceRegistry::GetMatchSeed(inst_id);
                if (stored != reported_seed) {
                    InstanceRegistry::SetMatchSeed(inst_id, reported_seed, reported_scheme);
                    Logger::Log("ipc",
                        "[IpcServer] match seed for instance %lld: stored=%llu reported=%llu scheme=%d (adopted reported)\n",
                        (long long)inst_id, (unsigned long long)stored,
                        (unsigned long long)reported_seed, reported_scheme);
                }
            }
            Logger::Log("ipc", "[IpcServer] INSTANCE_HELLO: instance_id=%lld seed=%llu scheme=%d\n",
                (long long)inst_id, (unsigned long long)reported_seed, reported_scheme);

            // Reject if instance_id is 0 (unassigned).
            if (inst_id == 0) {
                Logger::Log("ipc", "[IpcServer] INSTANCE_HELLO rejected: instance_id=0\n");
                pipe_->Close();
                return;
            }

            instance_id_ = inst_id;
            validated_ = true;

            // Register in g_sessions.
            {
                std::lock_guard<std::mutex> lock(sessions_mutex_);
                g_sessions[inst_id] = shared_from_this();
            }

            // Send ACK. stats_enabled=false on home maps — the DLL skips
            // all match-stats tracking/emission there (design 2026-06-12).
            auto info = InstanceRegistry::GetInstanceById(inst_id);
            is_home_map_ = info && info->is_home_map;
            nlohmann::json ack;
            ack["type"]          = IpcProtocol::MSG_INSTANCE_HELLO_ACK;
            ack["accepted"]      = true;
            ack["stats_enabled"] = !is_home_map_;
            // Finer-grained recording toggles: global (control-server.json)
            // AND per-queue (ga_queues.record_*). Queue rows default OFF —
            // recording follows competitive queues so PvE farming can't
            // reach MMR-facing data. queue_id 0 (ad-hoc / admin-spawned
            // instance) has no queue row and falls back to the globals,
            // which keeps test instances recordable.
            bool q_dev = true, q_eff = true;
            if (info && info->queue_id != 0) {
                Database::GetQueueStatsToggles(info->queue_id, q_dev, q_eff);
            }
            ack["device_stats_enabled"]  = IpcServer::stats_device_enabled_ && q_dev;
            ack["effectiveness_enabled"] = IpcServer::stats_effectiveness_enabled_ && q_eff;
            Logger::Log("ipc",
                "[IpcServer] stats toggles for instance %lld: queue=%u device_stats=%d effectiveness=%d\n",
                (long long)inst_id, info ? info->queue_id : 0,
                (int)(IpcServer::stats_device_enabled_ && q_dev),
                (int)(IpcServer::stats_effectiveness_enabled_ && q_eff));
            send(ack.dump());
            Logger::Log("ipc", "[IpcServer] INSTANCE_HELLO_ACK sent to instance_id=%lld\n",
                (long long)inst_id);
        }
        else if (type == IpcProtocol::MSG_ADMIN_ACTION) {
            handle_admin_action(j);
        }
        else if (type == IpcProtocol::MSG_INSTANCE_READY) {
            int64_t inst_id    = j.value("instance_id", (int64_t)0);
            int max_players    = j.value("max_players", 0);
            Logger::Log("ipc", "[IpcServer] INSTANCE_READY: instance_id=%lld max_players=%d\n",
                (long long)inst_id, max_players);
            InstanceRegistry::MarkReady(inst_id, max_players);

            // Players who asked to travel before this instance finished loading
            // are parked; release them now.
            if (auto ready = InstanceRegistry::GetInstanceById(inst_id)) {
                if (ready->is_home_map) TcpSession::OnHomeMapReady();
            }

            // Check if this instance was spawned for a pending match
            auto pending = MatchmakingService::ConsumePendingMatch(inst_id);
            if (pending) {
                Logger::Log("ipc", "[IpcServer] Instance %lld ready — sending MATCH_INVITATION to %zu players\n",
                    (long long)inst_id, pending->session_guids.size());
                MatchmakingService::TrackReadyMatchReservations(
                    inst_id, pending->queue_id, pending->game_mode,
                    pending->session_guids, pending->task_force_assignments,
                    pending->profile_ids, pending->mmrs, pending->cap);
                for (const auto& guid : pending->session_guids) {
                    int tf = 1;
                    auto tfit = pending->task_force_assignments.find(guid);
                    if (tfit != pending->task_force_assignments.end()) tf = tfit->second;
                    TcpSession::DeliverMatchInvitation(guid, inst_id, pending->game_mode, tf);
                }
            }
        }
        else if (type == IpcProtocol::MSG_PING) {
            Logger::Log("ipc", "[IpcServer] PING received, sending PONG\n");
            nlohmann::json pong;
            pong["type"] = IpcProtocol::MSG_PONG;
            send(pong.dump());
        }
        else if (type == IpcProtocol::MSG_PLAYER_REGISTER_ACK) {
            std::string guid = j.value("session_guid", "");
            bool success     = j.value("success", false);
            int pawn_id      = j.value("pawn_id", 0);
            Logger::Log("ipc", "[IpcServer] PLAYER_REGISTER_ACK: guid=%s success=%d pawn_id=%d\n",
                guid.c_str(), (int)success, pawn_id);
            IpcServer::DeliverAck(guid, success, pawn_id);
        }
        else if (type == IpcProtocol::MSG_GAME_EVENT) {
            std::string subtype = j.value("subtype", "");
            std::string guid    = j.value("session_guid", "");
            if (subtype == "chat_command_audit") {
                const std::string player  = j.value("player_name", "");
                const std::string command = j.value("command", "");
                const std::string outcome = j.value("outcome", "");
                const std::string details = j.value("details", "");
                const int64_t inst_id     = j.value("instance_id", instance_id_);
                Logger::Log("chat-command",
                    "[ChatCmd] %s player='%s' guid=%s instance=%lld outcome=%s details=%s\n",
                    command.c_str(), player.c_str(), guid.c_str(),
                    (long long)inst_id, outcome.c_str(), details.c_str());
                return;
            }
            Logger::Log("ipc", "[IpcServer] GAME_EVENT subtype=%s guid=%s\n",
                subtype.c_str(), guid.c_str());
            if (guid.empty()) {
                Logger::Log("ipc", "[IpcServer] GAME_EVENT: empty guid -- dropped\n");
                return;
            }
            TcpSession::DeliverGameEvent(guid, j);
        }
        else if (type == IpcProtocol::MSG_PLAYER_JOINED) {
            int64_t inst_id    = j.value("instance_id", (int64_t)0);
            std::string guid   = j.value("session_guid", "");
            int task_force     = j.value("task_force", 1);
            Logger::Log("ipc", "[IpcServer] PLAYER_JOINED: instance=%lld guid=%s tf=%d\n",
                (long long)inst_id, guid.c_str(), task_force);
            if (inst_id != 0 && !guid.empty()) {
                InstanceRegistry::UpdateInstancePlayerTaskForce(inst_id, guid, task_force);
            }
        }
        else if (type == IpcProtocol::MSG_PLAYER_LEFT) {
            int64_t inst_id    = j.value("instance_id", (int64_t)0);
            std::string guid   = j.value("session_guid", "");
            Logger::Log("ipc", "[IpcServer] PLAYER_LEFT: instance=%lld guid=%s\n",
                (long long)inst_id, guid.c_str());
            InstanceRegistry::MarkInstancePlayerLeft(inst_id, guid);
            StopNonHomeInstanceIfEmpty(inst_id, "last player left");

            // Backfill: a vacancy on a backfill_only-queue instance may be
            // fillable by a queued same-class player — evaluate now.
            if (auto inst = InstanceRegistry::GetInstanceById(inst_id)) {
                if (inst->queue_id != 0) {
                    auto qcfg = MatchmakingService::GetQueueConfig(inst->queue_id);
                    if (qcfg && qcfg->late_join_policy == LateJoinPolicy::BackfillOnly)
                        MatchmakingService::EvaluateQueue(inst->queue_id);
                }
            }
        }
        else if (type == IpcProtocol::MSG_PAWN_HEALTH_SNAPSHOT) {
            int64_t inst_id   = j.value("instance_id", (int64_t)0);
            std::string guid  = j.value("session_guid", "");
            if (inst_id == 0 || guid.empty()) return;

            SpectatorOverlayState::PawnSnapshot snap;
            snap.session_guid = guid;
            snap.task_force    = j.value("task_force", 0);
            snap.health        = j.value("health", 0);
            snap.health_max    = j.value("health_max", 0);
            snap.power         = j.value("power", 0.0f);
            snap.power_max     = j.value("power_max", 0.0f);
            // Filter the DLL's raw group-id dump down to the two curated
            // whitelists (OverlayIdCatalog) and split by kind -- effect ids
            // render as a tile icon, skill ids are pushed through but never
            // rendered. `seen` collapses ids the DLL reported more than once
            // (stacked instances of the same group, or duplicates across its
            // two source TArrays) so each id shows at most once either way.
            if (j.contains("effect_ids") && j["effect_ids"].is_array()) {
                std::unordered_set<int> seen;
                for (const auto& raw : j["effect_ids"]) {
                    if (!raw.is_number_integer()) continue;
                    const int id = raw.get<int>();
                    if (!seen.insert(id).second) continue;
                    if (OverlayIdCatalog::IsEffectId(id)) {
                        snap.effect_ids.push_back(id);
                    } else if (OverlayIdCatalog::IsSkillId(id)) {
                        snap.skill_ids.push_back(id);
                    }
                    // Not in either whitelist -- dropped.
                }
            }
            snap.updated_at = (int64_t)std::time(nullptr);
            SpectatorOverlayState::Update(inst_id, snap);
        }
        else if (type == IpcProtocol::MSG_MISSION_PROGRESS_SNAPSHOT) {
            int64_t inst_id = j.value("instance_id", (int64_t)0);
            if (inst_id == 0) return;

            MissionProgressState::MissionSnapshot snap;
            snap.mode = j.value("mode", "");
            if (snap.mode.empty()) return;

            // Universal, every mode.
            snap.mission_remaining_seconds = j.value("mission_remaining_seconds", 0.0f);
            snap.mission_timer_state       = j.value("mission_timer_state", 0);

            // Additive, not mutually exclusive by mode -- see
            // IpcProtocol.hpp's MSG_MISSION_PROGRESS_SNAPSHOT doc.
            if (snap.mode == "ticket" || snap.mode == "koth") {
                snap.attacker_points = j.value("attacker_points", 0);
                snap.defender_points = j.value("defender_points", 0);
                snap.points_to_win   = j.value("points_to_win", 0);
            }
            if (snap.mode == "raid") {
                snap.round_current = j.value("round_current", 0);
                snap.round_max     = j.value("round_max", 0);
                snap.friendly_health     = j.value("friendly_health", 0);
                snap.friendly_health_max = j.value("friendly_health_max", 0);
                snap.friendly_name       = j.value("friendly_name", "");
            }
            if (snap.mode == "raid" || snap.mode == "pve" || snap.mode == "superagent") {
                snap.boss_health     = j.value("boss_health", 0);
                snap.boss_health_max = j.value("boss_health_max", 0);
                snap.boss_name       = j.value("boss_name", "");
            }
            if (j.contains("objectives") && j["objectives"].is_array()) {
                for (const auto& raw : j["objectives"]) {
                    MissionProgressState::Objective obj;
                    obj.id              = raw.value("id", 0);
                    obj.name            = raw.value("name", "");
                    obj.priority        = raw.value("priority", 0);
                    obj.locked          = raw.value("locked", false);
                    obj.active          = raw.value("active", false);
                    obj.owner_taskforce = raw.value("owner_taskforce", 0);
                    obj.capture_pct     = raw.value("capture_pct", 0.0f);
                    snap.objectives.push_back(obj);
                }
            }

            snap.updated_at = (int64_t)std::time(nullptr);
            MissionProgressState::Update(inst_id, snap);
        }
        else if (type == IpcProtocol::MSG_INSTANCE_EMPTY) {
            int64_t inst_id = j.value("instance_id", (int64_t)0);
            Logger::Log("ipc", "[IpcServer] INSTANCE_EMPTY: instance=%lld\n", (long long)inst_id);
            // Home stays warm for mission returns; non-home instances have no
            // useful idle role once every player is gone.
            if (!StopNonHomeInstanceIfEmpty(inst_id, "instance empty")) {
                InstanceRegistry::SetLastEmptyAtIfEmpty(inst_id);
            }
        }
        else if (type == IpcProtocol::MSG_NEED_HOME_MAP) {
            // Mission instance ended a round and is warning us players are about
            // to click "End Mission" → they'll send GSC_CHANGE_INSTANCE{0,0}
            // expecting an immediate route back to home. Pre-spawn now so the
            // home instance is READY by the time that TCP packet lands.
            Logger::Log("ipc", "[IpcServer] NEED_HOME_MAP from instance=%lld\n",
                (long long)instance_id_);
            TcpSession::EnsureHomeMapWarm("MSG_NEED_HOME_MAP");
        }
        else if (type == IpcProtocol::MSG_MATCH_EVENT) {
            if (is_home_map_) return;  // home instances are not matches
            int64_t inst_id = j.value("instance_id", instance_id_);
            Database::MatchEventRow row;
            row.instance_id         = inst_id;
            row.game_time           = j.value("game_time", 0.0);
            row.event_type          = j.value("event_type", "");
            row.actor_user_id       = j.value("actor_user_id", (int64_t)0);
            row.actor_character_id  = j.value("actor_character_id", (int64_t)0);
            row.actor_bot_id        = j.value("actor_bot_id", 0);
            row.actor_task_force    = j.value("actor_task_force", 0);
            row.target_user_id      = j.value("target_user_id", (int64_t)0);
            row.target_character_id = j.value("target_character_id", (int64_t)0);
            row.target_bot_id       = j.value("target_bot_id", 0);
            row.target_task_force   = j.value("target_task_force", 0);
            row.owner_user_id       = j.value("owner_user_id", (int64_t)0);
            row.owner_character_id  = j.value("owner_character_id", (int64_t)0);
            row.device_id           = j.value("device_id", 0);
            row.detail              = j.value("detail", (int64_t)0);
            row.flags               = j.value("flags", 0);
            row.objective_point     = j.value("objective_point", 0);
            if (row.event_type.empty()) return;
            const int64_t event_id = Database::InsertMatchEvent(row);
            // KILL piggybacks its assists; ASSIST.detail = kill rowid.
            if (event_id != 0 && j.contains("assists") && j["assists"].is_array()) {
                for (const auto& a : j["assists"]) {
                    Database::MatchEventRow ar;
                    ar.instance_id         = inst_id;
                    ar.game_time           = row.game_time;
                    ar.event_type          = "ASSIST";
                    ar.actor_user_id       = a.value("user_id", (int64_t)0);
                    ar.actor_character_id  = a.value("character_id", (int64_t)0);
                    ar.actor_task_force    = a.value("task_force", 0);
                    ar.target_user_id      = row.target_user_id;
                    ar.target_character_id = row.target_character_id;
                    ar.target_bot_id       = row.target_bot_id;
                    ar.target_task_force   = row.target_task_force;
                    ar.detail              = event_id;
                    Database::InsertMatchEvent(ar);
                }
            }
        }
        else if (type == IpcProtocol::MSG_MATCH_STATS) {
            if (is_home_map_) return;
            Database::MatchPlayerStatsRow row;
            row.instance_id  = j.value("instance_id", instance_id_);
            row.user_id      = j.value("user_id", (int64_t)0);
            row.character_id = j.value("character_id", (int64_t)0);
            row.task_force   = j.value("task_force", 0);
            if (row.character_id == 0) return;
            if (j.contains("scores") && j["scores"].is_array()) {
                int i = 0;
                for (const auto& s : j["scores"]) {
                    if (i >= 11) break;
                    row.scores[i++] = s.is_number() ? s.get<int>() : 0;
                }
            }
            row.capture_seconds        = j.value("capture_seconds", 0.0);
            row.contest_seconds        = j.value("contest_seconds", 0.0);
            row.objective_captures     = j.value("objective_captures", 0);
            row.beacon_spawns_provided = j.value("beacon_spawns_provided", 0);
            row.beacon_spawns_used     = j.value("beacon_spawns_used", 0);
            row.beacons_destroyed      = j.value("beacons_destroyed", 0);
            row.time_played_seconds    = j.value("time_played_seconds", 0.0);
            Database::UpsertMatchPlayerStats(row);
        }
        else if (type == IpcProtocol::MSG_MATCH_DEVICE_STATS) {
            if (is_home_map_) return;
            Database::MatchDeviceStatsRow row;
            row.instance_id  = j.value("instance_id", instance_id_);
            row.user_id      = j.value("user_id", (int64_t)0);
            row.character_id = j.value("character_id", (int64_t)0);
            row.task_force   = j.value("task_force", 0);
            row.device_id    = j.value("device_id", 0);
            if (row.character_id == 0 || row.device_id == 0) return;
            row.damage          = j.value("damage", 0);
            row.healing         = j.value("healing", 0);
            row.player_kills    = j.value("player_kills", 0);
            row.bot_kills       = j.value("bot_kills", 0);
            row.debuffs_removed = j.value("debuffs_removed", 0);
            row.overheal        = j.value("overheal", 0);
            row.uses            = j.value("uses", 0);
            row.power_restored  = j.value("power_restored", 0);
            row.power_wasted    = j.value("power_wasted", 0);
            row.buffed_damage_dealt    = j.value("buffed_damage_dealt", 0);
            row.protected_damage_taken = j.value("protected_damage_taken", 0);
            row.rescues                = j.value("rescues", 0);
            row.boost_targets          = j.value("boost_targets", 0);
            row.boost_overwrites       = j.value("boost_overwrites", 0);
            row.boost_wasted_secs      = j.value("boost_wasted_secs", 0);
            QueueDeviceStatsRow(row);
        }
        else if (type == IpcProtocol::MSG_MISSION_ENDED) {
            // BeginEndMission fired on the mission instance. Stamp end_mission_at
            // on the parent row AND promote any DRAFTING successor to READY in
            // one DB transaction. After this, GSC_CHANGE_INSTANCE{0,0} from any
            // player still in this mission consults the parent's end_mission_at
            // + queue's continue_in_queue config to decide between home vs the
            // successor instance.
            int64_t inst_id = j.value("instance_id", (int64_t)0);
            if (inst_id == 0) inst_id = instance_id_;  // fallback to validated id
            int64_t successor = InstanceRegistry::MarkMissionEnded(inst_id);
            EventService::OnMatchEnded(inst_id);   // community event bookkeeping (no-op otherwise)
            Logger::Log("ipc", "[IpcServer] MISSION_ENDED: parent=%lld successor=%lld\n",
                (long long)inst_id, (long long)successor);

            // Final per-taskforce team-death totals (challenge bonus source
            // data for the external card-drops system).
            Database::SetInstanceDeathCounts(
                inst_id,
                j.value("count_deaths_attackers", 0),
                j.value("count_deaths_defenders", 0));

            // Win/stalemate outcome from the game's own win-state
            // computation (design 2026-06-12). Write-once.
            const std::string outcome = j.value("outcome", "");
            if (!outcome.empty()) {
                Database::SetInstanceOutcomeIfNull(
                    inst_id, outcome, j.value("winning_task_force", 0));
                // Fold the just-concluded match into both MMR engines now so
                // the next matchmaking round sees fresh ratings.
                MmrService::FoldUnprocessed();
            }

            // Populate pre-assigned teams for the successor so each
            // survivor's GSC_CHANGE_INSTANCE arrival lands them on a
            // policy-chosen team rather than the legacy hardcoded TF1.
            // Only meaningful for balanced policies (pinned queues route
            // 100% to one side anyway).
            if (successor != 0) {
                auto parent_info = InstanceRegistry::GetInstanceById(inst_id);
                if (parent_info && parent_info->queue_id != 0) {
                    auto queue_cfg = MatchmakingService::GetQueueConfig(parent_info->queue_id);
                    const bool is_balanced =
                        queue_cfg && (queue_cfg->taskforce_policy == TaskforcePolicy::Balanced
                                   || queue_cfg->taskforce_policy == TaskforcePolicy::BalancedPvp);
                    if (is_balanced) {
                        auto roster = InstanceRegistry::GetActivePlayersForInstance(inst_id);
                        std::vector<RoleWeightedSplit::PlayerSlot> slots;
                        slots.reserve(roster.size());
                        // MMR nudging is a PvP-only concern; plain Balanced
                        // gets neutral ratings (post-pass becomes a no-op).
                        const bool mmr_aware = queue_cfg->taskforce_policy
                                               == TaskforcePolicy::BalancedPvp;
                        for (const auto& r : roster) {
                            const double mmr = mmr_aware
                                ? MmrService::GetCurrentRating(r.user_id, r.profile_id)
                                : 1000.0;
                            slots.push_back({r.guid, r.profile_id, mmr});
                        }
                        auto assignment = RoleWeightedSplit::ComputeBatchAssignment(
                            slots, RoleWeightedSplit::TeamState{},
                            RoleWeightedSplit::TeamState{});
                        for (const auto& [guid, tf] : assignment) {
                            MatchmakingService::SetPreAssignedTeam(successor, guid, tf);
                        }
                        Logger::Log("matchmaking",
                            "[IpcServer] MISSION_ENDED pre-assigned %zu player(s) to successor=%lld policy=%s\n",
                            assignment.size(), (long long)successor,
                            queue_cfg->taskforce_policy == TaskforcePolicy::BalancedPvp
                                ? "balanced_pvp" : "balanced");
                    } else {
                        Logger::Log("matchmaking",
                            "[IpcServer] MISSION_ENDED parent=%lld policy not balanced — skipping pre-assignment\n",
                            (long long)inst_id);
                    }
                } else {
                    Logger::Log("matchmaking",
                        "[IpcServer] MISSION_ENDED parent=%lld has no queue_id — skipping pre-assignment\n",
                        (long long)inst_id);
                }
            }
            schedule_mission_end_force_exit(inst_id);
        }
        else if (type == IpcProtocol::MSG_REQUEST_SUCCESSOR) {
            // Pre-warm trigger: spawn a successor instance bound to this parent
            // via predecessor_instance_id. Dedupe against any existing non-
            // STOPPED successor (DRAFTING, READY, or STARTING — covers in-
            // flight spawns from a previous duplicate request).
            int64_t parent_id = j.value("instance_id", (int64_t)0);
            if (parent_id == 0) parent_id = instance_id_;
            auto existing = InstanceRegistry::GetSuccessor(parent_id);
            if (existing) {
                Logger::Log("ipc", "[IpcServer] REQUEST_SUCCESSOR parent=%lld → already has successor %lld state=%s (dedupe, no spawn)\n",
                    (long long)parent_id, (long long)existing->instance_id, existing->state.c_str());
            } else {
                IpcServer::TriggerSuccessor(parent_id);
            }
        }
        else if (type == IpcProtocol::MSG_REQUEST_TRAVEL) {
            // Map Transition omega volume. OpenWorldTravel validates the
            // destination and owns the one-instance-per-map guarantee.
            const std::string guid = j.value("session_guid", "");
            const uint32_t map_game_id =
                static_cast<uint32_t>(j.value("map_game_id", 0));
            Logger::Log("travel", "[IpcServer] REQUEST_TRAVEL guid=%s map_game_id=%u\n",
                guid.c_str(), map_game_id);
            OpenWorldTravel::Request(guid, map_game_id);
        }
        else if (type == IpcProtocol::MSG_REQUEST_REBALANCE) {
            // ~5s before setup ends. Rebalance the live roster using the
            // queue's taskforce policy, dispatching only the required moves.
            int64_t inst_id = j.value("instance_id", (int64_t)0);
            if (inst_id == 0) inst_id = instance_id_;

            auto inst = InstanceRegistry::GetInstanceById(inst_id);
            if (!inst || inst->queue_id == 0) {
                Logger::Log("team-balance",
                    "[IpcServer] REQUEST_REBALANCE inst=%lld has no queue — skipping\n",
                    (long long)inst_id);
            } else {
                auto queue_cfg = MatchmakingService::GetQueueConfig(inst->queue_id);
                const bool is_balanced =
                    queue_cfg && (queue_cfg->taskforce_policy == TaskforcePolicy::Balanced
                               || queue_cfg->taskforce_policy == TaskforcePolicy::BalancedPvp);
                if (!is_balanced) {
                    Logger::Log("team-balance",
                        "[IpcServer] REQUEST_REBALANCE inst=%lld policy not balanced — skipping\n",
                        (long long)inst_id);
                } else if (!queue_cfg->setup_rebalance) {
                    Logger::Log("team-balance",
                        "[IpcServer] REQUEST_REBALANCE inst=%lld declined by config (setup_rebalance=0)\n",
                        (long long)inst_id);
                } else {
                    auto rows = InstanceRegistry::GetActivePlayersForInstance(inst_id);
                    std::vector<RoleWeightedSplit::RosterEntry> roster;
                    roster.reserve(rows.size());
                    // Ratings pick WHICH surplus players move (PvP only);
                    // neutral values keep plain Balanced on list order.
                    const bool mmr_aware = queue_cfg->taskforce_policy
                                           == TaskforcePolicy::BalancedPvp;
                    for (const auto& r : rows) {
                        const double mmr = mmr_aware
                            ? MmrService::GetCurrentRating(r.user_id, r.profile_id)
                            : 1000.0;
                        roster.push_back({r.guid, r.profile_id, r.task_force, mmr});
                    }
                    auto class_delta = RoleWeightedSplit::ComputeRebalanceDelta(roster);
                    std::vector<RoleWeightedSplit::RosterEntry> adjusted = roster;
                    for (const auto& m : class_delta) {
                        for (auto& r : adjusted) {
                            if (r.guid == m.first) r.current_tf = m.second;
                        }
                    }
                    auto mmr_delta = RoleWeightedSplit::ComputeMmrOptimalDelta(adjusted);

                    std::unordered_map<std::string, int> delta = class_delta;
                    for (const auto& m : mmr_delta) delta[m.first] = m.second;

                    if (!RoleWeightedSplit::ShouldRebalance(roster, delta)) {
                        Logger::Log("team-balance",
                            "[IpcServer] REQUEST_REBALANCE inst=%lld balanced (players=%zu) — no moves\n",
                            (long long)inst_id, roster.size());
                    } else {
                        Logger::Log("team-balance",
                            "[IpcServer] REQUEST_REBALANCE inst=%lld moving %zu of %zu player(s)\n",
                            (long long)inst_id, delta.size(), roster.size());
                        // Bracket the batch with ga_match_events markers so
                        // the analyst can tell autobalance TEAM_CHANGEs from
                        // manual ones. Routed through the DLL (not inserted
                        // here) so the rows keep stream order around the
                        // TEAM_CHANGE rows the moves produce.
                        nlohmann::json start_marker;
                        start_marker["type"]       = IpcProtocol::MSG_EMIT_MATCH_EVENT;
                        start_marker["event_type"] = "AUTOBALANCE_START";
                        start_marker["detail"]     = (int64_t)delta.size();
                        IpcServer::SendToInstance(inst_id, start_marker.dump());
                        for (const auto& m : delta) {
                            ChatCommand::DispatchTeamMove(inst_id, m.first, m.second,
                                                          /*is_autobalance=*/true);
                        }
                        nlohmann::json end_marker;
                        end_marker["type"]       = IpcProtocol::MSG_EMIT_MATCH_EVENT;
                        end_marker["event_type"] = "AUTOBALANCE_END";
                        end_marker["detail"]     = (int64_t)delta.size();
                        IpcServer::SendToInstance(inst_id, end_marker.dump());
                    }
                }
            }
        }
        else {
            Logger::Log("ipc", "[IpcServer] Unknown message type: %s\n", type.c_str());
        }
    }

    void schedule_mission_end_force_exit(int64_t instance_id) {
        if (instance_id == 0) {
            return;
        }

        auto timer = std::make_shared<asio::steady_timer>(pipe_->GetExecutor());
        timer->expires_after(std::chrono::seconds(30));
        Logger::Log("ipc",
            "[IpcServer] MISSION_ENDED: force-exit timer armed parent=%lld delay=30s\n",
            (long long)instance_id);
        timer->async_wait([timer, instance_id](const asio::error_code& ec) {
            if (ec) {
                return;
            }

            auto inst = InstanceRegistry::GetInstanceById(instance_id);
            if (!inst || inst->state == "STOPPED" || inst->is_home_map
                || inst->end_mission_at == 0) {
                return;
            }

            auto roster = InstanceRegistry::GetActivePlayersForInstance(instance_id);
            Logger::Log("ipc",
                "[IpcServer] MISSION_ENDED: force-exit firing parent=%lld players=%zu\n",
                (long long)instance_id, roster.size());
            for (const auto& row : roster) {
                TcpSession::ForceMissionExit(row.guid, instance_id,
                    "mission ended timeout");
            }
            StopNonHomeInstanceIfEmpty(instance_id, "mission ended force-exit");
        });
    }

    void handle_admin_action(const nlohmann::json& j) {
        nlohmann::json ack;
        ack["type"] = IpcProtocol::MSG_ADMIN_ACTION_ACK;
        ack["subtype"] = j.value("subtype", "");
        ack["success"] = false;

        if (!pipe_->IsLocalPeer()) {
            Logger::Log("ipc", "[IpcServer] ADMIN_ACTION rejected: non-local/private source\n");
            ack["message"] = "admin actions are only accepted from local/private networks";
            send(ack.dump());
            return;
        }

        if (IpcServer::admin_token_.empty()) {
            Logger::Log("ipc", "[IpcServer] ADMIN_ACTION rejected: admin_token not configured\n");
            ack["message"] = "admin actions are disabled";
            send(ack.dump());
            return;
        }

        std::string token = j.value("token", "");
        if (token != IpcServer::admin_token_) {
            Logger::Log("ipc", "[IpcServer] ADMIN_ACTION rejected: bad token from %s\n",
                pipe_->PeerLabel().c_str());
            ack["message"] = "invalid admin token";
            send(ack.dump());
            return;
        }

        if (!IpcServer::admin_action_handler_) {
            ack["message"] = "admin action handler is not configured";
            send(ack.dump());
            return;
        }

        std::string message;
        const std::string subtype = j.value("subtype", "");
        const bool ok = IpcServer::admin_action_handler_(subtype, j, message);
        ack["success"] = ok;
        ack["message"] = message;
        send(ack.dump());
    }

    // ── Write pipeline (write_in_progress chain) ─────────────────────────────

    void send(const std::string& json_msg) {
        // Encode and enqueue. Kick write chain if not already running.
        write_queue_.push_back(IpcFraming::Encode(json_msg));
        if (!write_in_progress_) {
            write_in_progress_ = true;
            do_write();
        }
    }

    void do_write() {
        if (write_queue_.empty()) {
            write_in_progress_ = false;
            return;
        }

        // The pipe takes ownership of the frame buffer for the duration of the
        // write, so nothing here has to keep it alive.
        std::string frame = std::move(write_queue_.front());
        write_queue_.pop_front();

        auto self = shared_from_this();
        pipe_->WriteSome(std::move(frame),
            [this, self](const asio::error_code& ec, std::size_t /*bytes*/) {
                if (ec) {
                    Logger::Log("ipc", "[IpcServer] Write error: %s\n",
                        ec.message().c_str());
                    write_in_progress_ = false;
                    return;
                }
                // Chain next write.
                do_write();
            });
    }

    // ── Members ─────────────────────────────────────────────────────────────

    std::shared_ptr<FramePipe> pipe_;
    uint8_t                  header_buf_[4];
    std::vector<uint8_t>     body_buf_;
    std::deque<std::string>  write_queue_;
    bool                     write_in_progress_;
    int64_t                  instance_id_;   // 0 until INSTANCE_HELLO validated
    bool                     validated_;     // true after INSTANCE_HELLO accepted
    bool                     is_home_map_ = false;  // cached at HELLO; gates match-stats writes

    // IpcServer::SendToInstance calls IpcSession::send() -- grant access via friend.
    friend class IpcServer;

    // g_sessions and sessions_mutex_ accessed from dispatch() and on_disconnect().
    static std::mutex sessions_mutex_;
    static std::map<int64_t, std::weak_ptr<IpcSession>> g_sessions;
};

// ---------------------------------------------------------------------------
// IpcSession static members (defined here, in IpcServer.cpp TU)
// ---------------------------------------------------------------------------

std::mutex IpcSession::sessions_mutex_;
std::map<int64_t, std::weak_ptr<IpcSession>> IpcSession::g_sessions;

// ---------------------------------------------------------------------------
// IpcServer static members
// ---------------------------------------------------------------------------

std::mutex IpcServer::ack_mutex_;
std::map<std::string, std::function<void(bool, int)>> IpcServer::pending_acks_;
IpcServer::SuccessorSpawner IpcServer::successor_spawner_;
std::string IpcServer::admin_token_;
IpcServer::AdminActionHandler IpcServer::admin_action_handler_;
bool IpcServer::stats_device_enabled_        = true;
bool IpcServer::stats_effectiveness_enabled_ = true;

void IpcServer::SetStatsToggles(bool device_stats, bool effectiveness) {
    stats_device_enabled_        = device_stats;
    stats_effectiveness_enabled_ = effectiveness;
}

void IpcServer::SetSuccessorSpawner(SuccessorSpawner cb) {
    successor_spawner_ = std::move(cb);
}

void IpcServer::TriggerSuccessor(int64_t parent_instance_id) {
    if (successor_spawner_) {
        Logger::Log("ipc", "[IpcServer] REQUEST_SUCCESSOR parent=%lld → invoking spawner\n",
            (long long)parent_instance_id);
        successor_spawner_(parent_instance_id);
    } else {
        Logger::Log("ipc", "[IpcServer] REQUEST_SUCCESSOR parent=%lld but no spawner registered — dropped\n",
            (long long)parent_instance_id);
    }
}

void IpcServer::SetAdminToken(std::string token) {
    admin_token_ = std::move(token);
}

void IpcServer::SetAdminActionHandler(AdminActionHandler cb) {
    admin_action_handler_ = std::move(cb);
}

// ---------------------------------------------------------------------------
// IpcServer -- accepts game instance connections on the IPC port
// ---------------------------------------------------------------------------

IpcServer::IpcServer(asio::io_context& io, uint16_t port, const std::string& bind_addr)
    : io_(io) {
    // Used by QueueDeviceStatsRow to post its coalesced flush.
    g_ipcIo = &io;
    asio::error_code ec;
    acceptor_ = std::make_unique<asio::ip::tcp::acceptor>(io.get_executor());

    // Loopback by default: the IPC protocol has no authentication, so a
    // publicly reachable port would let anyone impersonate a game instance.
    // A bad/unparseable bind address aborts the listener instead of silently
    // falling back to 0.0.0.0.
    asio::ip::address bind_address = asio::ip::make_address(bind_addr, ec);
    if (ec) {
        Logger::Log("ipc", "[IpcServer] Invalid ipc_bind '%s': %s\n",
            bind_addr.c_str(), ec.message().c_str());
        return;
    }
    asio::ip::tcp::endpoint endpoint(bind_address, port);
    acceptor_->open(endpoint.protocol(), ec);
    if (ec) {
        Logger::Log("ipc", "[IpcServer] Open failed on port %d: %s\n", port, ec.message().c_str());
        return;
    }
    // Restore the implicit SO_REUSEADDR that asio's single-arg-endpoint
    // acceptor ctor used to set. Without it, restarting while a spawned
    // game instance's IPC socket lingers in TIME_WAIT makes bind() fail
    // with EADDRINUSE for up to 60s.
    acceptor_->set_option(asio::socket_base::reuse_address(true), ec);
    if (ec) {
        Logger::Log("ipc", "[IpcServer] set_option(reuse_address) failed on port %d: %s\n", port, ec.message().c_str());
        acceptor_->close();
        return;
    }
    acceptor_->bind(endpoint, ec);
    if (ec) {
        Logger::Log("ipc", "[IpcServer] Bind failed on port %d: %s\n", port, ec.message().c_str());
        acceptor_->close();
        return;
    }
    acceptor_->listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        Logger::Log("ipc", "[IpcServer] Listen failed on port %d: %s\n", port, ec.message().c_str());
        acceptor_->close();
        return;
    }
    listening_ = true;
    Logger::Log("ipc", "[IpcServer] Listening on %s:%d\n", bind_addr.c_str(), port);
    if (bind_address.is_loopback()) {
        // The most common way to get this wrong: the port serves instance traffic
        // and admin actions, and admin tooling in a bridge-network container
        // reaches the host at the docker gateway, not loopback.
        Logger::Log("ipc",
            "[IpcServer] note: loopback-only bind. Admin tools in a docker bridge "
            "container reach the host at the bridge gateway and will get "
            "\"Connection refused\"; set ipc_bind to 0.0.0.0 or run them with "
            "network_mode: host.\n");
    }
    do_accept();
}

void IpcServer::do_accept() {
    if (!acceptor_) return;
    acceptor_->async_accept([this](std::error_code ec, asio::ip::tcp::socket sock) {
        if (!ec) {
            // Don't log the raw TCP accept. It fires for every dashboard
            // admin poll (5s cadence from /api/players/online) and floods the
            // log. Genuine game instances log themselves via INSTANCE_HELLO;
            // admin actions log only on validation failure.
            auto session = std::make_shared<IpcSession>(
                std::make_shared<SocketFramePipe>(std::move(sock)));
            // Sessions are not tracked in g_sessions until INSTANCE_HELLO validates them.
            session->start();
        }
        if (listening_) do_accept();
    });
}

void IpcServer::AdoptPipe(std::shared_ptr<FramePipe> pipe) {
    if (!pipe) return;
    auto session = std::make_shared<IpcSession>(std::move(pipe));
    // Sessions are not tracked in g_sessions until INSTANCE_HELLO validates them,
    // same as an accepted socket.
    session->start();
}

namespace {

// If this is a PLAYER_REGISTER for an instance on another node, ship that player's
// rows to the node first. The bundle travels the same link ahead of the register,
// so by the time the instance is told about the player their character, skills,
// devices and inventory are already in its local database -- which is what the DLL
// queries synchronously the moment it spawns the pawn.
void SeedRemoteNodeWithPlayer(int64_t instance_id, const std::string& json_msg) {
    // Master -> instance traffic is low volume (registers, player actions, admin);
    // a parse per message is negligible and keeps this at one choke point.
    if (json_msg.find(IpcProtocol::MSG_PLAYER_REGISTER) == std::string::npos) return;

    auto j = nlohmann::json::parse(json_msg, nullptr, false, true);
    if (j.is_discarded() || j.value("type", "") != IpcProtocol::MSG_PLAYER_REGISTER) return;

    const auto user_id = j.value("user_id", (int64_t)0);
    const auto character_id = j.value("character_id", (int64_t)0);
    if (user_id <= 0) return;

    auto inst = InstanceRegistry::GetInstanceById(instance_id);
    if (!inst || inst->node_id == 0) return;   // local instance: nothing to ship

    std::string bundle, err;
    if (!PlayerBundle::Build(user_id, character_id, PlayerBundle::Direction::Down, bundle, err)) {
        Logger::Log("bundle", "[IpcServer] cannot build a player bundle for user=%lld: %s\n",
            (long long)user_id, err.c_str());
        return;
    }

    nlohmann::json msg = nlohmann::json::parse(bundle, nullptr, false, true);
    if (msg.is_discarded()) return;
    msg["type"]        = NodeMsg::kPlayerBundle;
    msg["instance_id"] = instance_id;
    msg["direction"]   = "down";

    if (!NodeRegistry::SendControl(inst->node_id, msg.dump())) {
        Logger::Log("bundle",
            "[IpcServer] cannot send the player bundle to node %d; instance=%lld will "
            "spawn %lld without local rows\n",
            inst->node_id, (long long)instance_id, (long long)character_id);
        return;
    }
    Logger::Log("bundle", "[IpcServer] seeded node %d with user=%lld character=%lld for instance=%lld\n",
        inst->node_id, (long long)user_id, (long long)character_id, (long long)instance_id);
}

}  // namespace

bool IpcServer::SendToInstance(int64_t instance_id, const std::string& json_msg) {
    SeedRemoteNodeWithPlayer(instance_id, json_msg);
    std::lock_guard<std::mutex> lock(IpcSession::sessions_mutex_);
    auto it = IpcSession::g_sessions.find(instance_id);
    if (it == IpcSession::g_sessions.end()) {
        Logger::Log("ipc", "[IpcServer] SendToInstance: no session for instance_id=%lld\n",
            (long long)instance_id);
        return false;
    }
    auto session = it->second.lock();
    if (!session) {
        IpcSession::g_sessions.erase(it);
        Logger::Log("ipc", "[IpcServer] SendToInstance: expired session for instance_id=%lld\n",
            (long long)instance_id);
        return false;
    }
    session->send(json_msg);
    return true;
}

void IpcServer::SyncPlayerEquipmentToOwner(int64_t instance_id, int64_t user_id,
                                           int64_t character_id, const char* why) {
    if (instance_id == 0 || user_id <= 0 || character_id <= 0) return;

    auto inst = InstanceRegistry::GetInstanceById(instance_id);
    if (!inst || inst->node_id == 0) return;   // local instance: it wrote this database

    std::string bundle, err;
    if (!PlayerBundle::Build(user_id, character_id, PlayerBundle::Direction::Down,
                             PlayerBundle::Scope::EquipAndSkills, bundle, err)) {
        Logger::Log("bundle",
            "[IpcServer] cannot build an equipment refresh for user=%lld character=%lld: %s\n",
            (long long)user_id, (long long)character_id, err.c_str());
        return;
    }
    nlohmann::json msg = nlohmann::json::parse(bundle, nullptr, false, true);
    if (msg.is_discarded()) return;
    msg["type"]        = NodeMsg::kPlayerBundle;
    msg["instance_id"] = instance_id;
    msg["direction"]   = "down";
    // Not a seating: the node already holds this player, so it must not log a
    // second "holding player" line for him.
    msg["refresh"]     = true;

    if (!NodeRegistry::SendControl(inst->node_id, msg.dump())) {
        Logger::Log("bundle",
            "[IpcServer] cannot send the equipment refresh to node %d (instance=%lld) after "
            "%s -- that node's copy is now behind\n",
            inst->node_id, (long long)instance_id, why ? why : "a save");
        return;
    }
    Logger::Log("bundle",
        "[IpcServer] refreshed node %d equipment for user=%lld character=%lld after %s\n",
        inst->node_id, (long long)user_id, (long long)character_id, why ? why : "a save");
}

void IpcServer::SyncPlayerCharacterColumns(int64_t instance_id, int64_t character_id) {
    if (instance_id == 0 || character_id <= 0) return;

    auto inst = InstanceRegistry::GetInstanceById(instance_id);
    if (!inst || inst->node_id == 0) return;   // local instance: it wrote this database

    sqlite3* db = Database::GetConnection();
    if (!db) return;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT COALESCE(current_item_profile_id, 0), COALESCE(last_respec_at, 0) "
            "FROM ga_characters WHERE id = ?",
            -1, &stmt, nullptr) != SQLITE_OK || !stmt) {
        Logger::Log("bundle",
            "[IpcServer] cannot read the character columns for character=%lld: %s\n",
            (long long)character_id, sqlite3_errmsg(db));
        return;
    }
    sqlite3_bind_int64(stmt, 1, character_id);
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return;
    }
    const int item_profile_id = sqlite3_column_int(stmt, 0);
    const int64_t last_respec_at = sqlite3_column_int64(stmt, 1);
    sqlite3_finalize(stmt);

    nlohmann::json msg;
    msg["type"]                    = NodeMsg::kPlayerCharacterSync;
    msg["instance_id"]             = instance_id;
    msg["character_id"]            = character_id;
    msg["current_item_profile_id"] = item_profile_id;
    msg["last_respec_at"]          = last_respec_at;

    if (!NodeRegistry::SendControl(inst->node_id, msg.dump())) {
        Logger::Log("bundle",
            "[IpcServer] cannot send the character columns to node %d (instance=%lld) -- "
            "that node's copy of character=%lld stays behind\n",
            inst->node_id, (long long)instance_id, (long long)character_id);
    }
}

void IpcServer::RegisterPendingAck(const std::string& session_guid,
                                   std::function<void(bool, int)> callback) {
    std::lock_guard<std::mutex> lock(ack_mutex_);
    pending_acks_[session_guid] = std::move(callback);
}

void IpcServer::ClearPendingAck(const std::string& session_guid) {
    std::lock_guard<std::mutex> lock(ack_mutex_);
    pending_acks_.erase(session_guid);
}

void IpcServer::DeliverAck(const std::string& session_guid, bool success, int pawn_id) {
    std::function<void(bool, int)> cb;
    {
        std::lock_guard<std::mutex> lock(ack_mutex_);
        auto it = pending_acks_.find(session_guid);
        if (it == pending_acks_.end()) {
            Logger::Log("ipc", "[IpcServer] DeliverAck: no pending ACK for guid %s (already timed out?)\n",
                session_guid.c_str());
            return;
        }
        cb = std::move(it->second);
        pending_acks_.erase(it);
    }
    cb(success, pawn_id);
}
