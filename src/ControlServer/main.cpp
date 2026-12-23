#include "src/ControlServer/Logger.hpp"
#include "src/ControlServer/EventService/EventService.hpp"
#include <chrono>
#include "src/ControlServer/Config/ControlServerConfig.hpp"
#include <map>
#include "src/ControlServer/Database/Database.hpp"
#include "src/ControlServer/MapGameInfo/MapGameInfo.hpp"
#include "src/ControlServer/PlayerSessionStore/PlayerSessionStore.hpp"
#include "src/ControlServer/InstanceRegistry/InstanceRegistry.hpp"
#include "src/ControlServer/InstanceSpawner/InstanceSpawner.hpp"
#include "src/ControlServer/NodeControl/NodeControl.hpp"
#include "src/ControlServer/OpenWorldTravel/OpenWorldTravel.hpp"
#include "src/ControlServer/TcpListener/TcpListener.hpp"
#include "src/ControlServer/ChatListener/ChatListener.hpp"
#include "src/ControlServer/IpcServer/IpcServer.hpp"
#include "src/ControlServer/NodeLink/NodeLinkServer.hpp"
#include "src/ControlServer/NodeLink/NodeMessages.hpp"
#include "src/ControlServer/MasterLease/MasterLease.hpp"
#include "src/ControlServer/NodeData/ContentSnapshot.hpp"
#include "src/ControlServer/NodeData/AgentArtifact.hpp"
#include "src/ControlServer/NodeAgent/NodeAgent.hpp"
#include "src/ControlServer/NodeRegistry/NodeRegistry.hpp"
#include "src/ControlServer/Placement/Placement.hpp"
#include "src/ControlServer/NodeStore/NodeStore.hpp"
#include "src/ControlServer/NodeStore/NodeKeyVault.hpp"
#include "src/ControlServer/SpectatorOverlay/OverlayHttpServer.hpp"
#include "src/ControlServer/PlayerSettingsApi/PlayerSettingsHttpServer.hpp"
#include "src/ControlServer/CustomMaps/CustomMaps.hpp"
#include "src/ControlServer/SpectatorOverlay/SpectatorOverlayState.hpp"
#include "src/ControlServer/SpectatorOverlay/MissionProgressState.hpp"
#include "src/Shared/IpcProtocol.hpp"
#include "src/ControlServer/TcpSession/TcpSession.hpp"
#include "src/ControlServer/MatchmakingService/MatchmakingService.hpp"
#include "src/ControlServer/MatchmakingService/SidePlacement.hpp"
#include "src/ControlServer/MmrService/MmrService.hpp"
#include <asio.hpp>
#include <thread>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <memory>
#include <csignal>
#include <functional>
#include <algorithm>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#if defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

// ---------------------------------------------------------------------------
// Signal handling for clean shutdown
// ---------------------------------------------------------------------------

static asio::io_context* g_io = nullptr;

static void on_signal(int /*sig*/) {
    if (g_io) {
        g_io->stop();
    }
}

static bool UpdateQueueField(uint32_t queue_id, const std::string& field,
                              const nlohmann::json& value, std::string& message) {
    // Whitelist: each field has its own type + range gate. Anything not
    // listed here is rejected.
    enum class Kind { Bool, Uint, NonNegUint, NonNegFloat, Enum, DivisorList };
    struct FieldSpec { const char* name; Kind kind; };
    static const FieldSpec kSpecs[] = {
        { "enabled",                   Kind::Bool        },
        { "continue_in_queue",         Kind::Bool        },
        { "requires_pvp_verification", Kind::Bool        },
        { "instant_pop_when_full",     Kind::Bool        },
        { "min_players_to_pop",        Kind::Uint        },  // >= 1
        { "max_players_per_instance", Kind::NonNegUint  },  // >= 0
        { "max_players_per_side",     Kind::NonNegUint  },  // >= 0
        { "max_players_per_team",     Kind::NonNegUint  },  // >= 0
        { "max_team_size",            Kind::NonNegUint  },  // >= 0
        { "pop_delay_seconds",        Kind::NonNegFloat },  // >= 0
        { "taskforce_policy",         Kind::Enum        },
        { "team_policy",              Kind::Enum        },
        { "team_side_policy",         Kind::Enum        },
        { "pop_delay_policy",         Kind::Enum        },
        { "map_recency_divisors",     Kind::DivisorList },  // CSV, each >= 1; empty = off
        { "strict_class_balance",     Kind::Bool        },
        { "pair_backfill",            Kind::Bool        },
        { "setup_rebalance",          Kind::Bool        },
        { "late_join_policy",         Kind::Enum        },
        // Whether concludes matches from this queue feed the MMR chain.
        { "is_rated",                 Kind::Bool        },
    };

    const FieldSpec* spec = nullptr;
    for (const auto& s : kSpecs) if (field == s.name) { spec = &s; break; }
    if (!spec) {
        message = "invalid queue field";
        return false;
    }

    int         bind_int    = 0;
    double      bind_double = 0.0;
    std::string bind_text;
    bool        is_double   = false;
    bool        is_text     = false;
    switch (spec->kind) {
        case Kind::Bool:
            if (!value.is_boolean()) { message = "value must be boolean"; return false; }
            bind_int = value.get<bool>() ? 1 : 0;
            break;
        case Kind::Uint: {
            if (!value.is_number_integer()) { message = "value must be integer"; return false; }
            int64_t v = value.get<int64_t>();
            if (v < 1) { message = std::string(spec->name) + " must be >= 1"; return false; }
            bind_int = (int)v;
            break;
        }
        case Kind::NonNegUint: {
            if (!value.is_number_integer()) { message = "value must be integer"; return false; }
            int64_t v = value.get<int64_t>();
            if (v < 0) { message = std::string(spec->name) + " must be >= 0"; return false; }
            bind_int = (int)v;
            break;
        }
        case Kind::NonNegFloat:
            if (!value.is_number()) { message = "value must be number"; return false; }
            bind_double = value.get<double>();
            if (bind_double < 0.0) { message = std::string(spec->name) + " must be >= 0"; return false; }
            is_double = true;
            break;
        case Kind::Enum: {
            if (!value.is_string()) { message = "value must be string"; return false; }
            bind_text = value.get<std::string>();
            // Validate with the same parsers the config loader uses, so the
            // accepted set can never drift from what ReloadQueues understands.
            bool ok = false;
            if      (field == "taskforce_policy") mm::ParseTaskforcePolicy(bind_text, &ok);
            else if (field == "team_policy")      mm::ParseTeamPolicy(bind_text, &ok);
            else if (field == "team_side_policy") mm::ParseTeamSidePolicy(bind_text, &ok);
            else if (field == "pop_delay_policy") mm::ParsePopDelayPolicy(bind_text, &ok);
            else if (field == "late_join_policy") mm::ParseLateJoinPolicy(bind_text, &ok);
            if (!ok) { message = "invalid value for " + field; return false; }
            is_text = true;
            break;
        }
        case Kind::DivisorList: {
            if (!value.is_string()) { message = "value must be string"; return false; }
            bind_text = value.get<std::string>();
            // Same parser the config loader uses — accepted syntax can't drift.
            bool ok = false;
            mm::ParseRecencyDivisors(bind_text, &ok);
            if (!ok) {
                message = "map_recency_divisors must be comma-separated numbers >= 1 (empty = off)";
                return false;
            }
            is_text = true;
            break;
        }
    }

    sqlite3* db = Database::GetConnection();
    if (!db) { message = "database is not open"; return false; }

    std::string sql = "UPDATE ga_queues SET " + field + " = ? WHERE queue_id = ?";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK || !stmt) {
        message = sqlite3_errmsg(db);
        return false;
    }
    if (is_text)        sqlite3_bind_text(stmt, 1, bind_text.c_str(), -1, SQLITE_TRANSIENT);
    else if (is_double) sqlite3_bind_double(stmt, 1, bind_double);
    else                sqlite3_bind_int(stmt, 1, bind_int);
    sqlite3_bind_int(stmt, 2, (int)queue_id);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) { message = sqlite3_errmsg(db); return false; }
    if (sqlite3_changes(db) == 0) { message = "queue not found"; return false; }

    if (is_text) {
        Logger::Log("matchmaking",
            "[Matchmaking] Admin update queue=%u field=%s value=%s → reloading\n",
            queue_id, field.c_str(), bind_text.c_str());
    } else if (is_double) {
        Logger::Log("matchmaking",
            "[Matchmaking] Admin update queue=%u field=%s value=%.2f → reloading\n",
            queue_id, field.c_str(), bind_double);
    } else {
        Logger::Log("matchmaking",
            "[Matchmaking] Admin update queue=%u field=%s value=%d → reloading\n",
            queue_id, field.c_str(), bind_int);
    }

    MatchmakingService::ReloadQueues();
    message = "queue updated and reloaded";
    return true;
}

static bool UpdatePoolEntry(uint32_t map_pool_id, const std::string& map_name,
                            const std::string& game_mode, const nlohmann::json& payload,
                            std::string& message) {
    if (map_name.empty() || game_mode.empty()) {
        message = "missing map_name or game_mode";
        return false;
    }

    sqlite3* db = Database::GetConnection();
    if (!db) {
        message = "database is not open";
        return false;
    }

    // Dynamic SET-clause builder: each entry is a SQL fragment + a bind
    // closure. Avoids the combinatorial explosion of optional-field
    // permutations. "= NULL" fragments use a no-op bind closure.
    struct SetClause {
        std::string sql_fragment;
        std::function<void(sqlite3_stmt*, int)> bind;
    };
    std::vector<SetClause> clauses;

    if (payload.contains("enabled") && payload["enabled"].is_boolean()) {
        const bool v = payload["enabled"].get<bool>();
        clauses.push_back({ "enabled = ?",
            [v](sqlite3_stmt* s, int i){ sqlite3_bind_int(s, i, v ? 1 : 0); } });
    }
    if (payload.contains("weight") && payload["weight"].is_number_integer()) {
        const int w = std::max(1, payload["weight"].get<int>());
        clauses.push_back({ "weight = ?",
            [w](sqlite3_stmt* s, int i){ sqlite3_bind_int(s, i, w); } });
    }
    // min_players / max_players: empty payload-value is impossible (caller
    // wouldn't include the key); null OR 0 → SQL NULL; positive integer
    // → that value; anything else rejected.
    for (const char* col : { "min_players", "max_players" }) {
        if (!payload.contains(col)) continue;
        const auto& v = payload[col];
        bool to_null = v.is_null() || (v.is_number_integer() && v.get<int>() == 0);
        if (to_null) {
            clauses.push_back({ std::string(col) + " = NULL",
                [](sqlite3_stmt*, int){} });
        } else if (v.is_number_integer() && v.get<int>() > 0) {
            const int n = v.get<int>();
            clauses.push_back({ std::string(col) + " = ?",
                [n](sqlite3_stmt* s, int i){ sqlite3_bind_int(s, i, n); } });
        } else {
            message = std::string(col) + " must be a non-negative integer or null";
            return false;
        }
    }

    if (clauses.empty()) {
        message = "no editable fields in payload";
        return false;
    }

    std::string sql = "UPDATE ga_map_pool_entries SET ";
    for (size_t i = 0; i < clauses.size(); ++i) {
        if (i > 0) sql += ", ";
        sql += clauses[i].sql_fragment;
    }
    sql += " WHERE map_pool_id = ? AND map_name = ? AND game_mode = ?";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK || !stmt) {
        message = sqlite3_errmsg(db);
        return false;
    }

    int col = 1;
    for (const auto& c : clauses) {
        c.bind(stmt, col);  // no-op for "= NULL" fragments
        if (c.sql_fragment.find('?') != std::string::npos) col++;
    }
    sqlite3_bind_int(stmt, col++, (int)map_pool_id);
    sqlite3_bind_text(stmt, col++, map_name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, col++, game_mode.c_str(), -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) { message = sqlite3_errmsg(db); return false; }
    if (sqlite3_changes(db) == 0) { message = "pool entry not found"; return false; }

    // Summary log: what was set, comma-joined.
    std::string summary;
    if (payload.contains("enabled") && payload["enabled"].is_boolean()) {
        if (!summary.empty()) summary += ",";
        summary += std::string("enabled=") + (payload["enabled"].get<bool>() ? "1" : "0");
    }
    if (payload.contains("weight") && payload["weight"].is_number_integer()) {
        if (!summary.empty()) summary += ",";
        summary += "weight=" + std::to_string(std::max(1, payload["weight"].get<int>()));
    }
    for (const char* k : { "min_players", "max_players" }) {
        if (!payload.contains(k)) continue;
        const auto& v = payload[k];
        if (!summary.empty()) summary += ",";
        summary += std::string(k) + "=";
        if (v.is_null() || (v.is_number_integer() && v.get<int>() == 0)) {
            summary += "NULL";
        } else {
            summary += std::to_string(v.get<int>());
        }
    }
    Logger::Log("matchmaking",
        "[Matchmaking] Admin update pool_entry=%u:%s:%s set=%s → reloading\n",
        map_pool_id, map_name.c_str(), game_mode.c_str(), summary.c_str());

    MatchmakingService::ReloadQueues();
    message = "pool entry updated and queues reloaded";
    return true;
}

static bool SpawnAdminInstance(const ControlServerConfig& cfg, const std::string& map_name,
                               const std::string& game_mode, int max_players,
                               int node_id, int64_t wanted_instance_id,
                               std::string& message) {
    if (map_name.empty() || game_mode.empty()) {
        message = "missing map_name or game_mode";
        return false;
    }
    if (max_players <= 0 || max_players > 1000) {
        message = "max_players must be between 1 and 1000";
        return false;
    }

    // Log the request as received, not as intended: if node_id shows 0 here the
    // caller never sent it, which is a different problem from it being ignored.
    Logger::Log("main",
        "Admin action: create-instance map=%s mode=%s max_players=%d node_id=%d instance_id=%lld\n",
        map_name.c_str(), game_mode.c_str(), max_players, node_id,
        (long long)wanted_instance_id);

    if (node_id != 0) {
        // Covers "not configured", "disabled", "not connected" and "at capacity"
        // in one place, with a message that says which.
        std::string why_not;
        if (!NodeRegistry::CanAcceptWork(node_id, why_not)) {
            message = why_not;
            return false;
        }
    }

    auto port = NodeControl::AllocatePort(cfg, node_id);
    if (!port) {
        message = "no UDP ports available";
        return false;
    }

    // An explicit instance id is operator convenience (aligning with logs, or
    // re-creating a row that was wiped). Refuse to clobber a live instance, but
    // allow reusing the id of a stopped one.
    int64_t instance_id = 0;
    if (wanted_instance_id > 0) {
        if (auto existing = InstanceRegistry::GetInstanceById(wanted_instance_id)) {
            if (existing->state != "STOPPED") {
                message = "instance " + std::to_string(wanted_instance_id) +
                          " already exists in state " + existing->state;
                return false;
            }
        }
        instance_id = InstanceRegistry::InsertStartingWithId(
            wanted_instance_id, map_name, game_mode, *port, 0, /*is_home_map=*/false,
            /*queue_id=*/0, /*predecessor_instance_id=*/0,
            /*access_mode=*/"OPEN", /*owner_party_ids=*/"", /*node_id=*/node_id,
            /*match_seed=*/0, /*victory_bonus_lives=*/0);
        if (instance_id == 0) {
            message = "could not create instance with the requested id";
            return false;
        }
    } else {
        instance_id = InstanceRegistry::InsertStarting(
            map_name, game_mode, *port, 0, /*is_home_map=*/false,
            /*queue_id=*/0, /*predecessor_instance_id=*/0,
            /*access_mode=*/"OPEN", /*owner_party_ids=*/"", /*node_id=*/node_id);
    }
    InstanceRegistry::SetMaxPlayers(instance_id, max_players);

    SpawnRequest req;
    req.map_name    = map_name;
    req.game_mode   = game_mode;
    req.udp_port    = *port;
    req.instance_id = instance_id;
    req.match_seed  = InstanceRegistry::GetMatchSeed(instance_id);
    req.node_id     = node_id;
    const SpawnOutcome spawned = NodeControl::Spawn(cfg, req);
    if (!spawned.dispatched) {
        InstanceRegistry::MarkStopped(instance_id);
        message = "instance spawn failed: " + spawned.error;
        return false;
    }
    if (spawned.pid > 0) InstanceRegistry::UpdatePid(instance_id, spawned.pid);
    const pid_t pid = spawned.pid;
    const std::string placement = node_id == 0
        ? std::string("local")
        : ("node '" + NodeRegistry::NameOf(node_id) + "' id=" + std::to_string(node_id));

    Logger::Log("main",
        "Admin action: created instance %lld pid=%d port=%d map=%s mode=%s max_players=%d on %s\n",
        (long long)instance_id, (int)pid, (int)*port, map_name.c_str(), game_mode.c_str(),
        max_players, placement.c_str());
    message = "instance created: " + std::to_string(instance_id) + " on " + placement;
    return true;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetConsoleOutputCP(CP_UTF8);
#endif

    std::string config_path = "control-server.json";
    bool wine_debug = false;

    // Parse CLI arguments
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "--help" || arg == "-h") {
            fprintf(stdout,
                "Usage: control-server [OPTIONS]\n"
                "\n"
                "Options:\n"
                "  --config=PATH     Path to JSON config file (default: control-server.json)\n"
                "  --config PATH     (space-separated form)\n"
                "  --wine-debug      Use winedbg with --command cont (prints crash traces)\n"
                "  --help, -h        Print this help and exit\n"
            );
            return 0;
        }
        else if (arg == "--wine-debug") {
            wine_debug = true;
        }
        else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        }
        else if (arg.rfind("--config=", 0) == 0) {
            config_path = arg.substr(9);
        }
        else {
            fprintf(stderr, "[control-server] Unknown argument: %s (use --help for usage)\n",
                arg.c_str());
        }
    }

    // Load config from JSON file (falls back to defaults if file is absent).
    ControlServerConfig cfg = ControlServerConfig::Load(config_path);
    cfg.wine_debug = wine_debug;

    // The node role is a different program shape (see NodeAgent.hpp) and takes
    // over here, before the master's startup: in particular the node must NOT
    // ignore SIGCHLD, because it reaps its own children to learn exit codes.
    if (cfg.IsNode()) {
        return NodeAgent::Run(cfg);
    }

#if defined(__linux__)
    // Exclude the control server's own PID from game_cpu_range. Spawned
    // instances are pinned into that range via sched_setaffinity, but
    // nothing previously stopped the kernel from also scheduling the
    // control server (matchmaking loop, DB writes, IPC, HTTP overlay)
    // onto those same cores, causing contention with live matches.
    if (cfg.game_cpu_range.lo >= 0 && cfg.game_cpu_range.hi >= cfg.game_cpu_range.lo) {
        const long nprocs = sysconf(_SC_NPROCESSORS_ONLN);
        if (nprocs > 0) {
            cpu_set_t mask;
            CPU_ZERO(&mask);
            for (long c = 0; c < nprocs; ++c) {
                if (c < cfg.game_cpu_range.lo || c > cfg.game_cpu_range.hi) {
                    CPU_SET(static_cast<int>(c), &mask);
                }
            }
            if (CPU_COUNT(&mask) > 0) {
                sched_setaffinity(0, sizeof(mask), &mask);
            } else {
                Logger::Log("main", "game_cpu_range covers all cores; control server left unpinned\n");
            }
        }
    }
#endif

    // Signal handlers for clean shutdown
    std::signal(SIGINT,  on_signal);
    std::signal(SIGTERM, on_signal);
#ifndef _WIN32
    std::signal(SIGCHLD, SIG_IGN);  // Auto-reap child zombies (Linux)
#endif

    Logger::Log("main", "Control server v0.0.9 starting...\n");

    Logger::Log("main", "Role: %s\n", cfg.role.c_str());

    // Node keys are sealed at rest, so the vault has to be armed before anything
    // reads ga_nodes.
    NodeKeyVault::Configure(cfg.node_key_secret);
    if (!NodeKeyVault::Configured()) {
        Logger::Log("main",
            "node_key_secret is not set -- node key storage is disabled and no node "
            "can authenticate\n");
    }

    // Initialize database
    Database::SetDbPath(cfg.db_path);
    Database::SetBaseDb(cfg.base_db);
    Database::Init();

    // One path for "the sites/nodes config changed", used at startup and after a
    // live edit: re-read from the database, refresh every in-memory copy, then let
    // the registry reconcile. Anything that reloads config calls this, so a
    // dashboard edit and a restart cannot produce different states.
    auto apply_config_from_db = [&cfg](bool initial) -> bool {
        std::string store_err;
        if (!NodeStore::Load(cfg, store_err)) {
            Logger::Log("main", "Failed to load sites/nodes from the database: %s\n",
                store_err.c_str());
            return false;
        }

        std::string why;
        const int master_site = cfg.ResolveSite(cfg.master_site, &why);
        if (initial) {
            if (cfg.master_site == 0) {
                Logger::Log("main", "master_site not set -- using site %d (%s)\n",
                    master_site, why.c_str());
            } else {
                Logger::Log("main", "master_site=%d (%s)\n", master_site, why.c_str());
            }
        }
        std::map<int, int> node_sites;
        for (const auto& node : cfg.nodes) {
            const int s = node.site > 0 ? node.site : master_site;
            node_sites[node.id] = s;
            if (initial) {
                Logger::Log("main", "node %d '%s': site %d%s\n", node.id, node.name.c_str(), s,
                    node.site > 0 ? "" : " (no site declared -- master's)");
            }
        }
        InstanceRegistry::SetSiteSources(master_site, node_sites);
        TcpSession::ReloadSiteConfig(cfg);
        if (!initial) NodeRegistry::Reload(cfg);
        return true;
    };

    // Sites and nodes are database rows; loaded before anything reads cfg
    // (TcpSession::Init's site list, the master-site resolution, NodeRegistry).
    if (!apply_config_from_db(/*initial=*/true)) return 1;

    // One live master per database. Two of them would both answer logins and both
    // hold a link for the same node id -- a failure mode nothing else prevents.
    if (!MasterLease::Acquire()) {
        Logger::Log("main", "Refusing to start: another master holds this database\n");
        return 1;
    }

    // Export the immutable game data nodes need to run matches. Non-fatal: a
    // master with no nodes still works, it just cannot hand content out.
    // Skipped outright when no node is configured -- there is nobody to hand it
    // to, and the build is pure startup cost.
    if (cfg.nodes.empty()) {
        Logger::Log("main", "no nodes configured -- skipping the content snapshot\n");
    } else {
        ContentSnapshot::Ensure(cfg.db_path, cfg.content_dir);
    }

    // Hash the artifacts nodes may need to converge on: this binary, and the proxy
    // DLL if node_dll points at one. Done once, before any node can attach.
    AgentArtifact::Init(cfg);

    // Preload the map_game_info registry from the shared DB. Safe to call
    // even if the table doesn't exist yet (control server may start before
    // any game-server has applied schema v51) — lookups just miss and
    // send_go_play_to_instance falls back to its hardcoded HQ defaults.
    MapGameInfo::Init();

    // Initialize session store
    PlayerSessionStore::Init();

    // Initialize instance registry
    InstanceRegistry::Init();
    //InstanceRegistry::SetHost(cfg.host); //skal: unused
    //InstanceRegistry::SetHost(cfg.host); //skal: unused

    // Create ASIO io_context and register signal handler reference
    // skal - moved here cause it's required during TcpSession::Init() if there is asio stuff done there
    //        such as dns resolution and the like - this was the source of my crashes
    asio::io_context io;
    g_io = &io;

    // Set network config for TcpSession responses
    if (!TcpSession::Init(io, cfg)) return 1;

    // Set IPC server stats flags
    IpcServer::SetStatsToggles(cfg.device_stats_enabled,cfg.effectiveness_enabled);

    // Clear stale instances from any previous (crashed) run
    InstanceRegistry::ClearStaleInstances();

    // Provision per-slot WINEPREFIXes if enabled. Idempotent — only clones
    // missing prefixes. Must run before any Spawn() so the first match
    // doesn't pay clone latency.
    if (!NodeControl::EnsureSlotPrefixes(cfg)) {
        Logger::Log("main", "EnsureSlotPrefixes failed — aborting startup\n");
        return 1;
    }

    // Initialize matchmaking. Init() reads ga_queues + ga_map_pool_entries from
    // the shared DB and constructs one MatchmakingService::Queue per enabled
    // row via RuleFactory. Edit queues without rebuilding by changing those
    // tables — see Database.cpp migrations + the `-reload-queues` chat command
    // for hot-reload semantics.
    //
    // Map pool note: maps that need to be downloaded by the client to work
    // (e.g. 3P_Beachhead2_P, 3P_Beachhead_P) belong in ga_map_pool_entries with
    // enabled=0 until the client downloads them.
    MatchmakingService::Init();

    // Seed / catch up the MMR engines (design 2026-07-12). First boot on an
    // empty history replays the entire match backlog; later boots fold
    // anything concluded while the control server was down.
    MmrService::FoldUnprocessed();

    // Provide queue-scoped running-instance info to matchmaking rules. Rules
    // iterate this list to find a seat-available instance regardless of map —
    // because pool-randomized queues can have instances on different maps,
    // map equality is no longer the join criterion. Filter is done in-memory
    // (small N — only READY mission instances live).
    MatchmakingService::SetInstanceProvider([](uint32_t queue_id) -> std::vector<RunningInstance> {
        // Gather ALL live state here so the rules stay pure functions of
        // (parties, instances): per-team seeds (live roster + reserved-but-not-
        // yet-arrived), access mode + owner parties, seats.
        auto all = InstanceRegistry::GetReadyMissionInstances();
        auto qcfg = MatchmakingService::GetQueueConfig(queue_id);
        const int queue_cap = qcfg ? (int)MatchmakingService::GetQueueInstanceCap(*qcfg) : 0;

        auto parse_owner_csv = [](const std::string& csv) {
            std::vector<uint64_t> ids;
            size_t i = 0;
            while (i < csv.size()) {
                size_t j = csv.find(',', i);
                if (j == std::string::npos) j = csv.size();
                if (j > i) ids.push_back(strtoull(csv.substr(i, j - i).c_str(), nullptr, 10));
                i = j + 1;
            }
            return ids;
        };

        std::vector<RunningInstance> filtered;
        filtered.reserve(all.size());
        for (const auto& inst : all) {
            if (inst.queue_id != queue_id) continue;
            RunningInstance ri;
            ri.instance_id  = inst.instance_id;
            ri.map_name     = inst.map_name;
            ri.game_mode    = inst.game_mode;
            ri.max_players  = queue_cap > 0 ? queue_cap : inst.max_players;
            ri.queue_id     = inst.queue_id;
            ri.access_mode  = mm::ParseAccessMode(inst.access_mode);
            ri.owner_party_ids = parse_owner_csv(inst.owner_party_ids);
            // Live roster -> per-team seed. MMR sums only for BalancedPvp
            // queues (steers newcomers toward the weaker side; neutral
            // elsewhere so non-PvP placement is unchanged).
            const auto seed_qcfg = MatchmakingService::GetQueueConfig(inst.queue_id);
            const bool seed_mmr_aware = seed_qcfg
                && seed_qcfg->taskforce_policy == TaskforcePolicy::BalancedPvp;
            for (const auto& r : InstanceRegistry::GetActivePlayersForInstance(inst.instance_id)) {
                TeamSeed& seed = (r.task_force == 2) ? ri.team2 : ri.team1;
                seed.size += 1;
                seed.heal_score += SidePlacement::HealValue(r.profile_id, r.task_force == 2 ? 2 : 1);
                seed.class_counts[r.profile_id] += 1;
                if (seed_mmr_aware) {
                    const double mmr =
                        MmrService::GetCurrentRating(r.user_id, r.profile_id);
                    seed.mmr_sum += mmr;
                    seed.class_mmr_sum[r.profile_id] += mmr;
                }
            }
            ri.player_count = ri.team1.size + ri.team2.size;
            filtered.push_back(std::move(ri));
        }

        // Merge reserved (popped-but-not-yet-registered) contributions.
        for (auto& reserved : MatchmakingService::GetReservedReadyInstances(queue_id)) {
            auto it = std::find_if(filtered.begin(), filtered.end(),
                [&](const RunningInstance& ri) { return ri.instance_id == reserved.instance_id; });
            if (it == filtered.end()) {
                reserved.max_players = queue_cap > 0 ? queue_cap : reserved.max_players;
                filtered.push_back(std::move(reserved));
                continue;
            }
            auto merge = [](TeamSeed& dst, const TeamSeed& src) {
                dst.size += src.size;
                dst.heal_score += src.heal_score;
                dst.mmr_sum += src.mmr_sum;
                for (const auto& [cls, n] : src.class_counts) dst.class_counts[cls] += n;
                for (const auto& [cls, v] : src.class_mmr_sum) dst.class_mmr_sum[cls] += v;
            };
            merge(it->team1, reserved.team1);
            merge(it->team2, reserved.team2);
            it->player_count = it->team1.size + it->team2.size;
        }

        filtered.erase(
            std::remove_if(filtered.begin(), filtered.end(),
                [](const RunningInstance& ri) {
                    return ri.max_players > 0 && ri.player_count >= ri.max_players;
                }),
            filtered.end());
        return filtered;
    });

    // Handle match pop: spawn instance or route to existing one
    MatchmakingService::SetMatchPopCallback(
        [&cfg](uint32_t queue_id, MatchResult result) {
            if (result.existing_instance_id) {
                // Route to existing instance — send invitation immediately
                Logger::Log("matchmaking",
                    "[Matchmaking] Routing %zu players to existing instance %lld\n",
                    result.session_guids.size(), (long long)*result.existing_instance_id);
                uint32_t cap = 0;
                if (auto qcfg = MatchmakingService::GetQueueConfig(queue_id)) {
                    cap = result.cap_override.value_or(
                        MatchmakingService::GetQueueInstanceCap(*qcfg));
                }
                MatchmakingService::TrackReadyMatchReservations(
                    *result.existing_instance_id, queue_id, result.game_mode,
                    result.session_guids, result.task_force_assignments,
                    result.profile_ids, result.mmrs, cap);
                for (const auto& guid : result.session_guids) {
                    int tf = 1;
                    auto it = result.task_force_assignments.find(guid);
                    if (it != result.task_force_assignments.end()) tf = it->second;
                    TcpSession::DeliverMatchInvitation(guid, *result.existing_instance_id, result.game_mode, tf);
                }
                return;
            }

            // Where does this match run? The players' own regions pick the first
            // site and config's fallback_order decides what to try next; the trace
            // is logged so a placement can be explained after the fact.
            std::string placement_trace;
            const auto placement = Placement::Choose(
                cfg, TcpSession::PreferredSitesOf(result.session_guids), &placement_trace);
            Logger::Log("matchmaking",
                "[Matchmaking] queue %u placement -> node %d (site %d)\n%s",
                queue_id, placement.node_id, placement.site, placement_trace.c_str());

            // Spawn new instance, on the node the placement chose.
            auto port = NodeControl::AllocatePort(cfg, placement.node_id);
            if (!port) {
                Logger::Log("matchmaking",
                    "[Matchmaking] No UDP ports available for match spawn on node %d\n",
                    placement.node_id);
                return;
            }

            // Carry the rule's access semantics onto the instance row so the
            // provider (and the invite-into-locked-match path) can read them
            // back. owner_party_ids -> CSV.
            std::string owner_csv;
            for (size_t i = 0; i < result.owner_party_ids.size(); ++i) {
                if (i) owner_csv += ",";
                owner_csv += std::to_string(result.owner_party_ids[i]);
            }
            const std::string access_str = mm::AccessModeToString(result.access_mode);

            int64_t instance_id = InstanceRegistry::InsertStarting(
                result.map_name, result.game_mode, *port, 0, /*is_home_map=*/false,
                /*queue_id=*/queue_id, /*predecessor_instance_id=*/0,
                access_str, owner_csv, /*node_id=*/placement.node_id);
            if (result.event_id != 0 && instance_id != 0)
                EventService::OnMatchSpawned(result.event_id, instance_id, result.map_name);

            // Register pending match BEFORE Spawn so the unwind path on a
            // spawn-failure (and the symmetric IPC-disconnect-before-READY
            // path in IpcServer) can call DiscardPendingMatchForDeadInstance
            // to unstick the matched players. Without this, a process that
            // fails to fork leaves its session_guids out of queue.players
            // with no way back.
            PendingMatch pending;
            pending.instance_id = instance_id;
            pending.queue_id = queue_id;
            pending.map_name = result.map_name;
            pending.game_mode = result.game_mode;
            pending.access_mode = result.access_mode;
            pending.owner_party_ids = result.owner_party_ids;
            pending.session_guids = std::move(result.session_guids);
            pending.task_force_assignments = std::move(result.task_force_assignments);
            pending.profile_ids = std::move(result.profile_ids);
            pending.mmrs = std::move(result.mmrs);
            // Honour rule-supplied cap_override (e.g. DoubleAgentRule seals
            // each match at its roster size). Falls back to the queue-wide
            // cap when the rule didn't override.
            auto qcfg = MatchmakingService::GetQueueConfig(queue_id);
            if (qcfg) {
                pending.cap = result.cap_override.value_or(
                    MatchmakingService::GetQueueInstanceCap(*qcfg));
            }
            MatchmakingService::AddPendingMatch(instance_id, std::move(pending));

            // Look up queue's configured difficulty so the instance runs
            // at the queue's tier instead of the DLL's map-name heuristic.

            // skal: intercept that and look for overriden difficulty (wich comes through the MatchResult)
            eDifficulty difficulty_type = eDifficulty::Default;
            uint32_t difficulty_id = 0;
            DifficultyScalar difficulty_scalar;
            if (result.difficulty_override) {
                difficulty_scalar = result.difficulty_override;
                difficulty_type = eDifficulty::Scalar;
                Logger::Log("main","[main] spawn instance, will use overriden difficulty: %.2f/%.2f\n",difficulty_scalar.HP,difficulty_scalar.Dmg);
            } else if (qcfg) {
                difficulty_id = qcfg->difficulty_value_id;
                if (difficulty_id != 0) {
                    difficulty_type = eDifficulty::Id;
                    Logger::Log("main","[main] spawn instance, will use difficulty %d\n",difficulty_id);
                } else {
                    Logger::Log("main","[main] spawn instance, will use default difficulty (from queue config)\n");
                }
            } else {
                Logger::Log("main","[main] spawn instance, will use default difficulty\n");
            }

            SpawnRequest req;
            req.map_name            = result.map_name;
            req.game_mode           = result.game_mode;
            req.udp_port            = *port;
            req.instance_id         = instance_id;
            req.difficulty_type     = difficulty_type;
            req.difficulty_value_id = difficulty_id;
            req.difficulty_scalar   = difficulty_scalar;
            req.match_seed          = InstanceRegistry::GetMatchSeed(instance_id);
            req.node_id             = placement.node_id;
            const SpawnOutcome spawned = NodeControl::Spawn(cfg, req);

            if (!spawned.dispatched) {
                Logger::Log("matchmaking",
                    "[Matchmaking] Failed to spawn instance for queue %u: %s\n",
                    queue_id, spawned.error.c_str());
                MatchmakingService::DiscardPendingMatchForDeadInstance(
                    instance_id, ("instance spawn failed: " + spawned.error).c_str());
                InstanceRegistry::MarkStopped(instance_id);
                return;
            }

            if (spawned.pid > 0) InstanceRegistry::UpdatePid(instance_id, spawned.pid);
            const pid_t pid = spawned.pid;

            Logger::Log("matchmaking",
                "[Matchmaking] Spawned instance %lld (pid=%d port=%d) for queue %u\n",
                (long long)instance_id, (int)pid, (int)*port, queue_id);
        }
    );

    // Successor spawner — invoked from IpcServer's MSG_REQUEST_SUCCESSOR
    // handler after dedupe. Picks a fresh (map, game_mode) at random from
    // the parent's queue's map_pool, so successors don't necessarily
    // inherit the parent's map — that's the whole point of pool-based
    // randomization. Binds the new row via predecessor_instance_id so
    // MarkReady lands it in DRAFTING (not READY); MSG_MISSION_ENDED on the
    // parent promotes DRAFTING → READY.
    IpcServer::SetSuccessorSpawner([&cfg](int64_t parent_instance_id) {
        auto parent = InstanceRegistry::GetInstanceById(parent_instance_id);
        if (!parent) {
            Logger::Log("main", "[SuccessorSpawner] parent_instance_id=%lld not found — aborting\n",
                (long long)parent_instance_id);
            return;
        }
        if (parent->queue_id == 0) {
            Logger::Log("main", "[SuccessorSpawner] parent_instance_id=%lld has no queue_id — refusing to spawn (continuation requires a queue context)\n",
                (long long)parent_instance_id);
            return;
        }
        // The DLL fires MSG_REQUEST_SUCCESSOR from any mission whose mode/score
        // condition trips — it doesn't know whether its queue is opted into
        // continuation. Gate here so non-continuing queues (e.g. SpecOps)
        // don't burn a slot on a successor nobody will ever join.
        if (!MatchmakingService::GetContinueInQueue(parent->queue_id)) {
            Logger::Log("main", "[SuccessorSpawner] Queue %u is not continue_in_queue — dropping successor request for parent=%lld\n",
                parent->queue_id, (long long)parent_instance_id);
            return;
        }
        const auto active = InstanceRegistry::GetActivePlayersForInstance(parent_instance_id);
        const int parent_count = (int)active.size();
        // DLC-locked pools: the successor carries the parent's players, so
        // narrow the pick to maps every continuing player owns (else most-owned).
        std::vector<std::vector<int64_t>> installed_sets;
        if (auto qcfg = MatchmakingService::GetQueueConfig(parent->queue_id)) {
            if (mm::PoolHasDlcMaps(*qcfg))
                for (const auto& ap : active)
                    installed_sets.push_back(Database::GetInstalledDlcIds(ap.user_id));
        }
        auto picked = MatchmakingService::PickRandomMapPoolEntryForCount(
            parent->queue_id, parent_count,
            installed_sets.empty() ? nullptr : &installed_sets);
        if (!picked) {
            Logger::Log("main", "[SuccessorSpawner] Queue %u has no map_pool configured — refusing successor for parent=%lld\n",
                parent->queue_id, (long long)parent_instance_id);
            return;
        }
        auto port = NodeControl::AllocatePort(cfg);
        if (!port) {
            Logger::Log("main", "[SuccessorSpawner] No UDP ports available for successor of %lld\n",
                (long long)parent_instance_id);
            return;
        }
        int64_t instance_id = InstanceRegistry::InsertStarting(
            picked->map_name, picked->game_mode, *port, 0, /*is_home_map=*/false,
            /*queue_id=*/parent->queue_id,
            /*predecessor_instance_id=*/parent_instance_id);
        // Successor inherits parent queue's difficulty_value_id.
        uint32_t queue_difficulty = 0;
        if (auto qcfg = MatchmakingService::GetQueueConfig(parent->queue_id)) {
            queue_difficulty = qcfg->difficulty_value_id;
        }
        // skal: afaik this is never used for pve mission, therefore the difficulty is always stock one
        //Logger::Log("skal","[main] spawn instance, default difficulty from being 'successor' map)\n");
        SpawnRequest req;
        req.map_name            = picked->map_name;
        req.game_mode           = picked->game_mode;
        req.udp_port            = *port;
        req.instance_id         = instance_id;
        req.difficulty_type     = eDifficulty::Id;
        req.difficulty_value_id = queue_difficulty;
        req.match_seed          = InstanceRegistry::GetMatchSeed(instance_id);
        const SpawnOutcome spawned = NodeControl::Spawn(cfg, req);
        if (!spawned.dispatched) {
            Logger::Log("main",
                "[SuccessorSpawner] Failed to spawn successor for parent=%lld: %s\n",
                (long long)parent_instance_id, spawned.error.c_str());
            InstanceRegistry::MarkStopped(instance_id);
            return;
        }
        if (spawned.pid > 0) InstanceRegistry::UpdatePid(instance_id, spawned.pid);
        const pid_t pid = spawned.pid;
        Logger::Log("main", "[SuccessorSpawner] Spawned successor %lld (pid=%d port=%d map=%s mode=%s) for parent=%lld queue=%u — will land in DRAFTING on INSTANCE_READY\n",
            (long long)instance_id, (int)pid, (int)*port,
            picked->map_name.c_str(), picked->game_mode.c_str(),
            (long long)parent_instance_id, parent->queue_id);
    });

    // Open-world zone spawner. Called by OpenWorldTravel when a Map Transition
    // omega volume targets a zone with no live instance. The one-instance-per-
    // map guarantee lives in OpenWorldTravel — this just does the spawn.
    // queue_id stays 0: these maps are never matchmade.
    OpenWorldTravel::SetSpawner([&cfg](const std::string& map_name,
                                       const std::string& game_mode,
                                       uint32_t difficulty_value_id) -> int64_t {
        auto port = NodeControl::AllocatePort(cfg);
        if (!port) {
            Logger::Log("travel", "[OpenWorldSpawner] No UDP ports available for '%s'\n",
                map_name.c_str());
            return 0;
        }

        int64_t instance_id = InstanceRegistry::InsertStarting(
            map_name, game_mode, *port, 0, /*is_home_map=*/false);
        Logger::Log("main","[main] spawn instance, will use default difficulty (from being open world map)\n");
        SpawnRequest req;
        req.map_name            = map_name;
        req.game_mode           = game_mode;
        req.udp_port            = *port;
        req.instance_id         = instance_id;
        req.difficulty_type     = eDifficulty::Id;
        req.difficulty_value_id = difficulty_value_id;
        req.match_seed          = InstanceRegistry::GetMatchSeed(instance_id);
        const SpawnOutcome spawned = NodeControl::Spawn(cfg, req);
        if (!spawned.dispatched) {
            Logger::Log("travel", "[OpenWorldSpawner] Spawn failed for '%s': %s\n",
                map_name.c_str(), spawned.error.c_str());
            InstanceRegistry::MarkStopped(instance_id);
            return 0;
        }
        if (spawned.pid > 0) InstanceRegistry::UpdatePid(instance_id, spawned.pid);
        const pid_t pid = spawned.pid;
        Logger::Log("travel",
            "[OpenWorldSpawner] Spawned '%s' instance_id=%lld pid=%d port=%d difficulty=%u\n",
            map_name.c_str(), (long long)instance_id, (int)pid, (int)*port, difficulty_value_id);
        return instance_id;
    });

    // Home map spawns on demand when the first player selects a character.
    TcpSession::SetHomeMapSpawner([&cfg]() {
        // Retry guard. A spawn that fails before the ga_instances row exists
        // leaves the registry saying "no home map", so nothing would stop the
        // next character select from spawning again -- and every attempt leaks a
        // whole game process. One real failure produced 41 processes, all with
        // -instanceid=0, all rejected at HELLO, each one retrying forever.
        static std::chrono::steady_clock::time_point last_attempt{};
        static int  consecutive_failures = 0;
        static bool gave_up = false;
        const auto attempted_at = std::chrono::steady_clock::now();

        if (gave_up) return;
        if (consecutive_failures > 0 &&
            attempted_at - last_attempt < std::chrono::seconds(15)) {
            return;   // still backing off
        }
        if (consecutive_failures >= 5) {
            gave_up = true;
            Logger::Log("main",
                "Home map spawn failed %d times -- giving up until restart. "
                "Any player selecting a character will have no home map.\n",
                consecutive_failures);
            return;
        }
        last_attempt = attempted_at;

        // Double-check: is there already a non-STOPPED home instance?
        // Only this master's own site counts: a node's hub in another region must
        // not stop the local spawner from serving local players.
        auto existing = InstanceRegistry::GetHomeInstance(cfg.ResolveSite(cfg.master_site, nullptr));
        if (existing) {
            Logger::Log("main", "Home map already exists (instance_id=%lld state=%s) — skipping spawn\n",
                (long long)existing->instance_id, existing->state.c_str());
            consecutive_failures = 0;
            return;
        }

        auto port = NodeControl::AllocatePort(cfg);
        if (!port) {
            Logger::Log("main", "No UDP ports available for home map spawn\n");
            ++consecutive_failures;
            return;
        }

        const int64_t instance_id = InstanceRegistry::InsertStarting(
            cfg.home_map_name, cfg.home_map_game_mode, *port, 0, /*is_home_map=*/true);
        if (instance_id <= 0) {
            // Whatever went wrong is logged by InsertStarting; what matters here
            // is not spawning a process that could never register.
            ++consecutive_failures;
            Logger::Log("main",
                "Home map spawn aborted: no ga_instances row (see the error above)\n");
            return;
        }

        SpawnRequest req;
        req.map_name    = cfg.home_map_name;
        req.game_mode   = cfg.home_map_game_mode;
        req.udp_port    = *port;
        req.instance_id = instance_id;
        req.match_seed  = InstanceRegistry::GetMatchSeed(instance_id);
        const SpawnOutcome spawned = NodeControl::Spawn(cfg, req);
        if (!spawned.dispatched) {
            Logger::Log("main", "Failed to spawn home map instance: %s\n",
                spawned.error.c_str());
            InstanceRegistry::MarkStopped(instance_id);
            ++consecutive_failures;
            return;
        }
        consecutive_failures = 0;
        if (spawned.pid > 0) InstanceRegistry::UpdatePid(instance_id, spawned.pid);
        const pid_t pid = spawned.pid;

        Logger::Log("main", "Home map instance spawned on demand: instance_id=%lld pid=%d port=%d\n",
            (long long)instance_id, (int)pid, (int)*port);
    });

    // Hand the io_context to MatchmakingService so it can schedule
    // pop-delay timers. Must happen BEFORE any TCP/chat listener starts
    // (those can trigger AddPlayer which may start a delay timer).
    MatchmakingService::SetIoContext(&io);
    // TeamService schedules its invite-expiry timers on the same io_context.
    TeamService::SetIoContext(&io);
    EventService::Init(&io);
    CustomMaps::Init(&io, &cfg);

    Logger::Log("main", "Binding TCP listener on port %d\n", (int)cfg.tcp_port);
    // Bind TCP listener (GA client connections)
    TcpListener listener(io, cfg.tcp_port);
    if (!listener.IsListening()) {
        Logger::Log("main", "TCP listener failed; aborting startup\n");
        return 1;
    }

    Logger::Log("main", "Binding chat listener on port %d\n", (int)cfg.chat_port);
    ChatSession::SetAnnouncers(cfg.announcers);
    // Bind chat listener (GA chat connections — separate port)
    ChatListener chat_listener(io, cfg.chat_port);
    if (!chat_listener.IsListening()) {
        Logger::Log("main", "Chat listener failed; aborting startup\n");
        return 1;
    }

    Logger::Log("main", "Binding IPC listener on port %d\n", (int)cfg.ipc_port);
    // Bind IPC server (game instance connections)
    IpcServer ipc_server(io, cfg.ipc_port, cfg.ipc_bind);
    if (!ipc_server.IsListening()) {
        Logger::Log("main", "IPC listener failed; aborting startup\n");
        return 1;
    }

    // Spectator broadcast overlay HTTP endpoint. Non-fatal if it fails to
    // bind or overlay_http_port is left at its 0 default — the feature is
    // opt-in, unlike the listeners above.
    OverlayHttpServer overlay_http(io, cfg.overlay_bind, cfg.overlay_http_port, cfg.overlay_token);
    // The website's write path for player settings. Separate listener from the
    // overlay on purpose: this one is loopback-only and refuses to start
    // without admin_token, because it changes other accounts' preferences.
    PlayerSettingsHttpServer player_settings_http(
        io, cfg.settings_api_bind, cfg.settings_api_port,
        cfg.settings_api_token.empty() ? cfg.admin_token : cfg.settings_api_token);

    Logger::Log("main", "All listeners bound\n");

    // ---------------------------------------------------------------------
    // Multi-node: who the master may place instances on, and how it hears
    // about them. The master is node 0, i.e. the local spawner, so a
    // single-machine deployment runs with an empty nodes[] and behaves
    // exactly as it did before this existed.
    // ---------------------------------------------------------------------
    NodeRegistry::Init(cfg);
    NodeRegistry::SetHooks({
        [](int node_id) {
            Logger::Log("node", "[main] node '%s' (id=%d) is available\n",
                NodeRegistry::NameOf(node_id).c_str(), node_id);
        },
        [](int node_id, const std::string& reason) {
            Logger::Log("node", "[main] node '%s' (id=%d) went away: %s\n",
                NodeRegistry::NameOf(node_id).c_str(), node_id, reason.c_str());
            // A node dying ends every match it was hosting, exactly as a local
            // spawn failure would. The per-instance unwinding already ran when
            // the tunnel streams closed (IpcSession::on_disconnect); this just
            // makes the pending-match cleanup explicit for anything that was
            // still waiting on a spawn that will now never complete.
            for (const auto& inst : InstanceRegistry::GetAllRunningInstances()) {
                if (inst.node_id != node_id) continue;
                MatchmakingService::DiscardPendingMatchForDeadInstance(
                    inst.instance_id, "node disconnected");
            }
        },
        [](int node_id, int64_t instance_id, std::uint16_t udp_port, int pid) {
            Logger::Log("node", "[main] node '%s' (id=%d) reports instance=%lld port=%u pid=%d\n",
                NodeRegistry::NameOf(node_id).c_str(), node_id,
                (long long)instance_id, (unsigned)udp_port, pid);
        },
        [](int node_id, int64_t instance_id, const std::string& reason) {
            Logger::Log("node", "[main] node '%s' (id=%d) failed to start instance=%lld: %s\n",
                NodeRegistry::NameOf(node_id).c_str(), node_id,
                (long long)instance_id, reason.c_str());
            MatchmakingService::DiscardPendingMatchForDeadInstance(
                instance_id, "remote spawn failed");
        },
        [](int node_id, int64_t instance_id, int exit_code) {
            Logger::Log("node", "[main] node '%s' (id=%d) instance=%lld exited (code=%d)\n",
                NodeRegistry::NameOf(node_id).c_str(), node_id,
                (long long)instance_id, exit_code);
        },
    });

    std::shared_ptr<NodeLink::Server> node_link;
    if (!cfg.nodes.empty()) {
        node_link = std::make_shared<NodeLink::Server>(io, cfg.node_port, cfg.node_bind);
        const bool started = node_link->Start(
            [](const std::string& node_name, NodeCrypto::Key& out) {
                return NodeRegistry::LookupKey(node_name, out);
            },
            [](std::shared_ptr<NodeLink::Link> link) {
                NodeRegistry::Attach(std::move(link));
            },
            [](const std::string& peer, const std::string& reason) {
                Logger::Log("node", "[main] node handshake from %s refused: %s\n",
                    peer.c_str(), reason.c_str());
            });
        if (!started) {
            Logger::Log("main", "Node link listener failed; aborting startup\n");
            return 1;
        }
    } else {
        Logger::Log("main",
            "No nodes configured (nodes[] empty) — running single-machine; the node "
            "link listener stays down\n");
    }

    IpcServer::SetAdminToken(cfg.admin_token);
    IpcServer::SetAdminActionHandler([&cfg, &apply_config_from_db](const std::string& subtype,
                                            const nlohmann::json& payload,
                                            std::string& message) -> bool {
        if (subtype == "stop-instance") {
            int64_t instance_id = payload.value("instance_id", (int64_t)0);
            if (instance_id == 0) {
                message = "missing instance_id";
                return false;
            }

            auto inst = InstanceRegistry::GetInstanceById(instance_id);
            if (!inst) {
                message = "instance not found";
                return false;
            }
            if (inst->state == "STOPPED") {
                message = "instance is already stopped";
                return false;
            }

            Logger::Log("main", "Admin action: stopping instance %lld (pid=%d, map=%s)\n",
                (long long)inst->instance_id, inst->pid, inst->map_name.c_str());
            NodeControl::Stop(*inst, "admin stop-instance");
            InstanceRegistry::MarkStopped(inst->instance_id);
            message = "instance stop requested";
            return true;
        }

        if (subtype == "move-players") {
            int64_t target_instance_id = payload.value("target_instance_id", (int64_t)0);
            int target_task_force = payload.value("target_task_force", 0);
            const auto players = payload.value("players", nlohmann::json::array());
            if (target_instance_id == 0) {
                message = "missing target_instance_id";
                return false;
            }
            if (target_task_force != 1 && target_task_force != 2) {
                message = "target_task_force must be 1 or 2";
                return false;
            }
            if (!players.is_array() || players.empty()) {
                message = "missing players";
                return false;
            }

            int requested = 0;
            int skipped = 0;
            int failed = 0;
            for (const auto& player : players) {
                std::string guid = player.value("session_guid", "");
                if (guid.empty()) {
                    ++skipped;
                    continue;
                }
                int64_t source_instance_id = player.value("source_instance_id", (int64_t)0);
                int source_task_force = player.value("source_task_force", 0);
                std::string player_message;
                if (TcpSession::AdminMovePlayerToInstance(guid, target_instance_id,
                        target_task_force, source_instance_id, source_task_force,
                        player_message)) {
                    ++requested;
                } else {
                    ++failed;
                    Logger::Log("main", "Admin move-players failed for %s: %s\n",
                        guid.c_str(), player_message.c_str());
                }
            }

            message = "move requested=" + std::to_string(requested)
                + " failed=" + std::to_string(failed)
                + " skipped=" + std::to_string(skipped);
            return requested > 0 && failed == 0;
        }

        if (subtype == "reload-queues") {
            MatchmakingService::ReloadQueues();
            message = "queues reloaded";
            return true;
        }

        if (subtype == "update-queue") {
            uint32_t queue_id = payload.value("queue_id", 0u);
            std::string field = payload.value("field", "");
            if (queue_id == 0) {
                message = "missing queue_id";
                return false;
            }
            if (!payload.contains("value")) {
                message = "missing value";
                return false;
            }
            return UpdateQueueField(queue_id, field, payload["value"], message);
        }

        if (subtype == "update-pool-entry") {
            uint32_t map_pool_id = payload.value("map_pool_id", 0u);
            if (map_pool_id == 0) {
                message = "missing map_pool_id";
                return false;
            }
            return UpdatePoolEntry(map_pool_id,
                payload.value("map_name", std::string()),
                payload.value("game_mode", std::string()),
                payload,
                message);
        }

        if (subtype == "create-instance") {
            // node_id is optional and defaults to 0 (this machine). Until
            // placement exists (phase 3) this is the only way to ask for an
            // instance on a specific node.
            // node_id / instance_id are optional. node_id defaults to 0 (this
            // machine) and is how an instance is placed on a specific node until
            // placement exists; instance_id defaults to 0 ("assign one").
            return SpawnAdminInstance(cfg,
                payload.value("map_name", std::string()),
                payload.value("game_mode", std::string()),
                payload.value("max_players", 0),
                payload.value("node_id", 0),
                static_cast<int64_t>(payload.value("instance_id", (long long)0)),
                message);
        }

        if (subtype == "ban") {
            const std::string target = payload.value("target", std::string());
            const std::string reason = payload.value("reason", std::string());
            if (target != "account" && target != "ip" && target != "both") {
                message = "target must be one of account|ip|both";
                return false;
            }
            if (reason.empty()) {
                message = "reason is required";
                return false;
            }
            int64_t user_id = payload.value("user_id", (int64_t)0);
            const std::string username = payload.value("username", std::string());
            const std::string ip       = payload.value("ip",       std::string());

            if (target == "account" || target == "both") {
                if (user_id == 0 && !username.empty()) {
                    user_id = Database::FindUserIdByUsername(username);
                }
                if (user_id == 0) {
                    message = "account ban needs user_id or a known username";
                    return false;
                }
            }
            if (target == "ip" || target == "both") {
                if (ip.empty()) {
                    message = "ip ban needs ip";
                    return false;
                }
            }

            int kicked = 0;
            if (target == "account" || target == "both") {
                Database::InsertOrReplaceUserBan(user_id, reason);
                Logger::Log("ban", "[ban] admin ban target=account user=%lld reason=\"%s\"\n",
                    (long long)user_id, reason.c_str());
                kicked += TcpSession::KickSessionsForUser(user_id);
            }
            if (target == "ip" || target == "both") {
                Database::InsertOrReplaceIpBan(ip, reason);
                Logger::Log("ban", "[ban] admin ban target=ip ip=%s reason=\"%s\"\n",
                    ip.c_str(), reason.c_str());
                kicked += TcpSession::KickSessionsForIp(ip);
            }

            message = "banned target=" + target + " kicked=" + std::to_string(kicked);
            return true;
        }

        if (subtype == "unban") {
            const std::string target = payload.value("target", std::string());
            if (target != "account" && target != "ip") {
                message = "target must be account or ip";
                return false;
            }
            if (target == "account") {
                int64_t user_id = payload.value("user_id", (int64_t)0);
                if (user_id == 0) {
                    const std::string username = payload.value("username", std::string());
                    if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
                }
                if (user_id == 0) {
                    message = "account unban needs user_id or a known username";
                    return false;
                }
                Database::LiftUserBan(user_id);
                Logger::Log("ban", "[ban] admin unban target=account user=%lld\n", (long long)user_id);
                message = "unbanned account user_id=" + std::to_string(user_id);
                return true;
            }
            const std::string ip = payload.value("ip", std::string());
            if (ip.empty()) {
                message = "ip unban needs ip";
                return false;
            }
            Database::LiftIpBan(ip);
            Logger::Log("ban", "[ban] admin unban target=ip ip=%s\n", ip.c_str());
            message = "unbanned ip=" + ip;
            return true;
        }

        if (subtype == "pvp-toggle") {
            int64_t user_id = payload.value("user_id", (int64_t)0);
            if (user_id == 0) {
                const std::string username = payload.value("username", std::string());
                if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
            }
            if (user_id == 0) {
                message = "pvp-toggle needs user_id or a known username";
                return false;
            }
            const bool verified = payload.value("verified", false);
            if (!Database::SetUserPvpVerification(user_id, verified)) {
                message = "failed to update verified_for_pvp";
                return false;
            }
            Logger::Log("admin", "[admin] pvp-toggle user_id=%lld verified=%d\n",
                (long long)user_id, verified ? 1 : 0);
            message = std::string("verified_for_pvp set to ") + (verified ? "1" : "0") +
                      " for user_id=" + std::to_string(user_id);
            return true;
        }

        if (subtype == "reset-password") {
            int64_t user_id = payload.value("user_id", (int64_t)0);
            if (user_id == 0) {
                const std::string username = payload.value("username", std::string());
                if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
            }
            if (user_id == 0) {
                message = "reset-password needs user_id or a known username";
                return false;
            }
            if (!Database::ClearUserVerifier(user_id)) {
                message = "failed to clear password verifier";
                return false;
            }
            Logger::Log("admin", "[admin] reset-password user_id=%lld (verifier cleared)\n",
                (long long)user_id);
            message = "password reset for user_id=" + std::to_string(user_id) +
                      " (next login re-registers the password)";
            return true;
        }

        if (subtype == "set-role") {
            // Grants/revokes an entry in ga_user_roles (e.g. role="spectator").
            // No in-game self-service UI — this admin_token-gated action (same
            // local/private-network + token gate as every other admin action)
            // is the only way to grant a role, which is what makes spectator
            // access abuse-resistant: a player can never self-grant it.
            int64_t user_id = payload.value("user_id", (int64_t)0);
            if (user_id == 0) {
                const std::string username = payload.value("username", std::string());
                if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
            }
            if (user_id == 0) {
                message = "set-role needs user_id or a known username";
                return false;
            }
            const std::string role = payload.value("role", std::string());
            if (role.empty()) {
                message = "set-role needs a non-empty role";
                return false;
            }
            const bool granted = payload.value("granted", true);
            if (granted) {
                Database::GrantRole(user_id, role);
            } else {
                Database::RevokeRole(user_id, role);
            }
            Logger::Log("admin", "[admin] set-role user_id=%lld role=%s granted=%d\n",
                (long long)user_id, role.c_str(), granted ? 1 : 0);
            message = "role '" + role + "' " + (granted ? "granted to" : "revoked from") +
                      " user_id=" + std::to_string(user_id);
            return true;
        }

        if (subtype == "set-user-dlc") {
            // Flips an account's installed flag for one ga_dlc pack (string
            // identifier, e.g. "surfside-atoll-pvp-maps"). Used by the dashboard users
            // page and later by the launcher-driven install sync. Takes effect
            // on the player's next GET_TICKET_INFO poll — no relog needed.
            int64_t user_id = payload.value("user_id", (int64_t)0);
            if (user_id == 0) {
                const std::string username = payload.value("username", std::string());
                if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
            }
            if (user_id == 0) {
                message = "set-user-dlc needs user_id or a known username";
                return false;
            }
            const std::string dlc = payload.value("dlc", std::string());
            if (dlc.empty()) {
                message = "set-user-dlc needs a non-empty dlc identifier";
                return false;
            }
            const bool installed = payload.value("installed", false);
            if (!Database::SetUserDlc(user_id, dlc, installed)) {
                message = "unknown dlc identifier '" + dlc + "' or update failed";
                return false;
            }
            Logger::Log("admin", "[admin] set-user-dlc user_id=%lld dlc=%s installed=%d\n",
                (long long)user_id, dlc.c_str(), installed ? 1 : 0);
            message = "dlc '" + dlc + "' " + (installed ? "installed for" : "removed from") +
                      " user_id=" + std::to_string(user_id);
            return true;
        }

        if (subtype == "set-user-note") {
            int64_t user_id = payload.value("user_id", (int64_t)0);
            if (user_id == 0) {
                const std::string username = payload.value("username", std::string());
                if (!username.empty()) user_id = Database::FindUserIdByUsername(username);
            }
            if (user_id == 0) {
                message = "set-user-note needs user_id or a known username";
                return false;
            }
            const std::string note = payload.value("note", std::string());
            if (!Database::SetUserAdminNotes(user_id, note)) {
                message = "failed to update admin_notes";
                return false;
            }
            Logger::Log("admin", "[admin] set-user-note user_id=%lld len=%zu\n",
                (long long)user_id, note.size());
            message = "admin_notes updated for user_id=" + std::to_string(user_id);
            return true;
        }

        if (subtype == "store-ip-check") {
            // Batch upsert of geo/VPN lookup results the dashboard fetched
            // from the external service. The dashboard's DB handle is
            // read-only, so persistence goes through here.
            const auto checks = payload.value("checks", nlohmann::json::array());
            if (!checks.is_array() || checks.empty()) {
                message = "store-ip-check needs a non-empty checks array";
                return false;
            }
            int stored = 0;
            for (const auto& c : checks) {
                if (!c.is_object()) continue;
                const std::string ip = c.value("ip", std::string());
                if (ip.empty()) continue;
                if (Database::UpsertIpCheck(ip,
                        c.value("country_code", std::string()),
                        c.value("country", std::string()),
                        c.value("isp", std::string()),
                        c.value("proxy", false),
                        c.value("hosting", false))) {
                    ++stored;
                }
            }
            Logger::Log("admin", "[admin] store-ip-check stored=%d of %d\n",
                stored, (int)checks.size());
            message = "stored " + std::to_string(stored) + " ip check(s)";
            return stored > 0;
        }

        if (subtype == "list-online") {
            // Snapshot of live TcpSessions for the dashboard "Online now" panel.
            // The admin-action wire format only carries {ok, message}, so we
            // stuff the JSON array into `message` as a string for the
            // dashboard to parse on the Python side.
            nlohmann::json arr = nlohmann::json::array();
            TcpSession::ForEachLiveSession([&arr](const TcpSession::OnlineSnapshot& snap) {
                arr.push_back({
                    {"session_guid", snap.session_guid},
                    {"user_id",      snap.user_id},
                    {"username",     snap.username},
                    {"ip",           snap.ip},
                    {"instance_id",  snap.instance_id},
                    {"login_at",     snap.login_at}
                });
            });
            message = arr.dump();
            return true;
        }

        // --- Sites and nodes (rows in ga_sites / ga_nodes) --------------------
        // Every mutation bumps config_rev and then reloads, so the dashboard sees
        // its change take effect immediately and the poll below is only a safety
        // net for edits made outside the dashboard (sqlite3, scripts).
        if (subtype == "list-nodes") {
            // Config rows from the database, merged with the live registry so the
            // dashboard can show health, load and last error next to each node.
            // Snapshot() returns by value, so hold it: pointers into the returned
            // vector would dangle the moment the range-for ends.
            const auto snapshot = NodeRegistry::Snapshot();
            std::map<int, NodeRuntime> live;
            for (const auto& rt : snapshot) live[rt.id] = rt;

            // Site id -> label, so the dashboard can show "Europe" rather than "2".
            std::map<int, std::string> site_labels;
            std::map<int, int> site_msgs;
            for (const auto& site : cfg.sites) {
                site_labels[site.id] = site.label;
                site_msgs[site.id]   = site.name_msg_id;
            }

            nlohmann::json arr = nlohmann::json::array();
            for (const auto& node : cfg.nodes) {
                nlohmann::json row = {
                    {"id",       node.id},
                    {"name",     node.name},
                    {"site",     node.site},
                    {"site_label", site_labels.count(node.site) ? site_labels[node.site]
                                                                : std::string()},
                    {"site_msg_id", site_msgs.count(node.site) ? site_msgs[node.site] : 0},
                    {"address",  node.address},
                    {"capacity", node.capacity},
                    {"home_map", node.home_map},
                    {"enabled",  node.enabled},
                    {"has_key",  !node.key.empty()},
                    {"connected", false},
                    {"health",   "configured"},
                    {"instances", 0},
                    {"last_error", ""},
                };
                auto it = live.find(node.id);
                if (it != live.end()) {
                    const NodeRuntime& rt = it->second;
                    const bool up = NodeRegistry::IsUp(node.id);
                    row["connected"]  = up;
                    row["health"]     = up ? "up" : "down";
                    row["instances"]  = (int)rt.instances.size();
                    row["last_error"] = rt.last_error;
                    row["agent_version"] = rt.agent_version;
                    row["agent_hash"]    = rt.agent_hash;
                    const auto& mine = AgentArtifact::Agent();
                    row["agent_current"] = mine.ok && !rt.agent_hash.empty() &&
                                           rt.agent_hash == mine.hash;
                    row["dll_name"]   = rt.dll_name;
                    row["content_hash"] = rt.content_hash;
                }
                arr.push_back(std::move(row));
            }
            message = arr.dump();
            return true;
        }

        if (subtype == "list-sites") {
            nlohmann::json arr = nlohmann::json::array();
            for (const auto& site : cfg.sites) {
                arr.push_back({{"id", site.id},
                               {"name_msg_id", site.name_msg_id},
                               {"label", site.label},
                               {"enabled", site.enabled}});
            }
            message = arr.dump();
            return true;
        }

        if (subtype == "save-node") {
            NodeStore::NodeRecord rec;
            rec.id       = payload.value("id", 0);
            rec.name     = payload.value("name", "");
            rec.site     = payload.value("site", 0);
            rec.address  = payload.value("address", "");
            rec.capacity = payload.value("capacity", 0);
            rec.home_map = payload.value("home_map", false);
            rec.enabled  = payload.value("enabled", true);
            rec.key      = payload.value("key", "");   // "" = leave the stored key alone
            std::string err;
            if (!NodeStore::SaveNode(rec, err)) {
                message = err;
                return false;
            }
            if (!apply_config_from_db(/*initial=*/false)) {
                message = "saved, but reload failed -- see the master log";
                return false;
            }
            message = "node " + std::to_string(rec.id) + " saved";
            return true;
        }

        if (subtype == "delete-node") {
            const int id = payload.value("id", 0);
            std::string err;
            if (!NodeStore::DeleteNode(id, err)) {
                message = err;
                return false;
            }
            if (!apply_config_from_db(/*initial=*/false)) {
                message = "deleted, but reload failed -- see the master log";
                return false;
            }
            message = "node " + std::to_string(id) + " deleted";
            return true;
        }

        if (subtype == "save-site") {
            NodeStore::SiteRecord rec;
            rec.id          = payload.value("id", 0);
            rec.name_msg_id = payload.value("name_msg_id", 0);
            rec.label       = payload.value("label", "");
            rec.enabled     = payload.value("enabled", true);
            rec.sort_order  = payload.value("sort_order", 0);
            std::string err;
            if (!NodeStore::SaveSite(rec, err)) {
                message = err;
                return false;
            }
            if (!apply_config_from_db(/*initial=*/false)) {
                message = "saved, but reload failed -- see the master log";
                return false;
            }
            message = "site " + std::to_string(rec.id) + " saved";
            return true;
        }

        if (subtype == "delete-site") {
            const int id = payload.value("id", 0);
            std::string err;
            if (!NodeStore::DeleteSite(id, err)) {
                message = err;
                return false;
            }
            if (!apply_config_from_db(/*initial=*/false)) {
                message = "deleted, but reload failed -- see the master log";
                return false;
            }
            message = "site " + std::to_string(id) + " deleted";
            return true;
        }

        if (subtype == "reload-config") {
            if (!apply_config_from_db(/*initial=*/false)) {
                message = "reload failed -- see the master log";
                return false;
            }
            message = "sites/nodes reloaded from the database";
            return true;
        }

        if (subtype == "mmr-reseed") {
            // Wipes ALL engines' history and replays every recorded match.
            // Dashboard-only (deliberately no chat command — abuse surface).
            message = MmrService::Reseed();
            return true;
        }

        if (subtype == "set-mmr-engine") {
            const std::string engine = payload.value("engine", "");
            if (!MmrService::SetActiveEngine(engine)) {
                message = "engine must be 'wl', 'perf' or 'team'";
                return false;
            }
            message = "active MMR engine set to " + engine;
            return true;
        }

        message = "unknown admin action subtype";
        return false;
    });

    // Master lease heartbeat. Keeps the lease alive and warns if it was taken.
    auto lease_timer = std::make_shared<asio::steady_timer>(io);
    std::function<void()> schedule_lease_beat;
    schedule_lease_beat = [&lease_timer, &schedule_lease_beat]() {
        lease_timer->expires_after(std::chrono::seconds(MasterLease::kHeartbeatSeconds));
        lease_timer->async_wait([&schedule_lease_beat](std::error_code ec) {
            if (ec) return;  // timer cancelled (shutdown)
            MasterLease::Heartbeat();
            schedule_lease_beat();
        });
    };
    schedule_lease_beat();

    // Node health. Must run well inside NodeMsg::kStaleAfterMs so a node that
    // stops heartbeating is noticed before it is asked to do anything.
    auto node_tick_timer = std::make_shared<asio::steady_timer>(io);
    std::function<void()> schedule_node_tick;
    schedule_node_tick = [&io, &node_tick_timer, &schedule_node_tick, &apply_config_from_db]() {
        node_tick_timer->expires_after(std::chrono::seconds(5));
        node_tick_timer->async_wait([&io, &node_tick_timer, &schedule_node_tick,
                                     &apply_config_from_db](std::error_code ec) {
            if (ec) return;  // timer cancelled (shutdown)
            NodeRegistry::Tick();

            // Safety net: dashboard mutations reload synchronously, this catches
            // edits made any other way (sqlite3, a script, another tool). One
            // indexed read every 5 s.
            static int64_t last_rev = -1;
            const int64_t rev = NodeStore::Revision();
            if (rev >= 0 && rev != last_rev) {
                const bool first = last_rev < 0;
                last_rev = rev;
                if (!first) {
                    Logger::Log("main",
                        "[main] config_rev is now %lld -- reloading sites/nodes\n",
                        (long long)rev);
                    apply_config_from_db(/*initial=*/false);
                }
            }

            schedule_node_tick();
        });
    };
    schedule_node_tick();

    // Periodic idle instance cleanup (every 60 seconds, kills instances empty for 5+ minutes)
    auto idle_timer = std::make_shared<asio::steady_timer>(io);
    std::function<void()> schedule_idle_check;
    schedule_idle_check = [&io, &idle_timer, &schedule_idle_check]() {
        idle_timer->expires_after(std::chrono::seconds(60));
        idle_timer->async_wait([&io, &idle_timer, &schedule_idle_check](std::error_code ec) {
            if (ec) return;  // timer cancelled (shutdown)

            auto idle = InstanceRegistry::GetIdleInstances(300);  // 5 minutes
            for (const auto& inst : idle) {
                Logger::Log("main", "Idle cleanup: killing instance %lld (pid=%d, map=%s) — empty for 5+ minutes\n",
                    (long long)inst.instance_id, inst.pid, inst.map_name.c_str());
                NodeControl::Stop(inst, "idle cleanup");
                InstanceRegistry::MarkStopped(inst.instance_id);
            }

            // Ghost-player reconciliation: instance-occupancy rows are only
            // cleared by PLAYER_LEFT events, so one lost event (instance
            // hiccup, control-server restart, missed engine reap) leaves a
            // player "in an instance" forever. A row whose session guid has
            // no live control connection is such a ghost: close any leftover
            // engine-side connection (PLAYER_CLOSE → state flip → engine
            // reap) and mark the row left. Idempotent — racing a normal
            // disconnect just repeats no-op cleanup.
            for (const auto& ref : InstanceRegistry::GetAllActiveInstancePlayers()) {
                if (TcpSession::HasLiveSession(ref.session_guid)) continue;
                Logger::Log("main",
                    "Ghost cleanup: guid=%s in instance %lld has no live control session — clearing\n",
                    ref.session_guid.c_str(), (long long)ref.instance_id);
                nlohmann::json close_msg;
                close_msg["type"]           = IpcProtocol::MSG_PLAYER_CLOSE;
                close_msg["session_guid"]   = ref.session_guid;
                close_msg["register_token"] = 0;
                IpcServer::SendToInstance(ref.instance_id, close_msg.dump());
                InstanceRegistry::MarkInstancePlayerLeft(ref.instance_id, ref.session_guid);
            }

            // Same reasoning as the ghost-player reconciliation above, for
            // the spectator overlay's transient state: an instance a
            // spectator visited and then left (with nobody ever polling it
            // again) would otherwise hold those entries until the instance
            // itself stops, which for a still-running match could be a long
            // time. Sweep() prunes stale entries everywhere unconditionally.
            SpectatorOverlayState::Sweep();
            MissionProgressState::Sweep();

            schedule_idle_check();
        });
    };
    schedule_idle_check();

    Logger::Log("main", "Control server ready. TCP port %d, Chat port %d, IPC port %d, DB %s, home_map=%s\n",
        (int)cfg.tcp_port, (int)cfg.chat_port, (int)cfg.ipc_port, cfg.db_path.c_str(), cfg.home_map_name.c_str());

    // Run event loop -- blocks until io.stop() or all work complete.
    // INSTANCE_READY from the game DLL will call InstanceRegistry::MarkReady() asynchronously.
    io.run();

    Logger::Log("main", "Control server shutting down — terminating spawned instances.\n");

    // Stop every spawned game-instance before exit. InstanceSpawner owns
    // platform-specific process teardown: Linux uses process groups; Windows
    // terminates the tracked child process handle by PID.
    {
        auto running = InstanceRegistry::GetAllRunningInstances();
        Logger::Log("main", "  %zu running instance(s) to terminate\n", running.size());
        for (const auto& inst : running) {
            // Remote instances get an INSTANCE_STOP over the link. Decided
            // policy (design S12): a master restart ends the matches, so this
            // deliberately matches what a local instance gets.
            NodeControl::Stop(inst, "control-server shutdown", 2);
            InstanceRegistry::MarkStopped(inst.instance_id);
        }
    }

    // Close every node link only after the stops above have been queued, so a
    // node can actually act on them.
    if (node_link) {
        for (const auto& node : NodeRegistry::Snapshot()) {
            if (node.health == NodeHealth::Configured) continue;
            NodeRegistry::Detach(node.id, "control-server shutdown");
        }
        node_link->Stop();
    }

    MasterLease::Release();

    Logger::Log("main", "Control server shutdown complete.\n");
    g_io = nullptr;

    return 0;
}
