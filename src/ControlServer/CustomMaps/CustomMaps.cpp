#include "src/ControlServer/CustomMaps/CustomMaps.hpp"

#include "src/ControlServer/Auth/LoginAuth.hpp"
#include "src/ControlServer/Config/ControlServerConfig.hpp"
#include "src/ControlServer/Database/Database.hpp"
#include "src/ControlServer/InstanceRegistry/InstanceRegistry.hpp"
#include "src/ControlServer/Logger.hpp"
#include "src/ControlServer/MapGameInfo/MapGameInfo.hpp"
#include "src/ControlServer/MatchmakingService/MatchmakingService.hpp"
#include "src/ControlServer/NodeControl/NodeControl.hpp"
#include "src/ControlServer/PlayerSessionStore/PlayerSessionStore.hpp"
#include "src/ControlServer/TcpSession/TcpSession.hpp"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr size_t kMaxTests      = 2;
constexpr int    kStartSeconds  = 180;
constexpr size_t kMaxMapNameLen = 60;

struct Test {
    int64_t     user_id = 0;
    std::string player;
    std::string map_name;
    std::string base_map;
    std::string sha256;
    std::string game_mode;
    uint32_t    difficulty  = 0;
    int         task_force  = 1;
    int64_t     instance_id = 0;
    int         waited      = 0;
    std::string state;   // installing | starting | ready | failed | ended
    std::string error;
    std::shared_ptr<asio::steady_timer> timer;

    bool Active() const { return state == "installing" || state == "starting" || state == "ready"; }
};

asio::io_context*          g_io  = nullptr;
const ControlServerConfig* g_cfg = nullptr;
std::map<int64_t, std::shared_ptr<Test>> g_tests;   // by user, io thread only

CustomMaps::Reply Refuse(int status, const std::string& message) {
    return {status, {{"error", message}}};
}

bool OnlyNameCharacters(const std::string& s) {
    for (const char c : s) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return !s.empty() && s.size() <= kMaxMapNameLen;
}

std::string Sha256OfFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (data.empty()) return "";
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (const uint8_t b : LoginAuth::Sha256(data.data(), data.size())) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

void Fail(Test& t, const std::string& error, const std::string& detail) {
    t.state = "failed";
    t.error = error;
    Logger::Log("custom-maps", "[CustomMaps] test of %s by user=%lld failed: %s (%s)\n",
        t.map_name.c_str(), (long long)t.user_id, error.c_str(), detail.c_str());
}

// Runs on its own thread: hashing and copying ~50 MB would hold up every login.
// Returns what went wrong, or "".
std::string InstallFile(const fs::path& source, const fs::path& target, const std::string& sha256) {
    std::error_code ec;
    if (fs::exists(target, ec)) {
        return Sha256OfFile(target.string()) == sha256 ? "" : "another map with this name is installed";
    }
    if (!fs::is_regular_file(fs::symlink_status(source, ec))) return "source file not found: " + source.string();
    fs::create_directories(target.parent_path(), ec);
    const fs::path part = target.string() + ".tmp";
    fs::copy_file(source, part, fs::copy_options::overwrite_existing, ec);
    if (ec) return "copy failed: " + ec.message();

    unsigned char magic[4] = {};
    std::ifstream(part, std::ios::binary).read(reinterpret_cast<char*>(magic), 4);
    const unsigned char package[4] = {0xC1, 0x83, 0x2A, 0x9E};
    if (std::memcmp(magic, package, 4) != 0 || Sha256OfFile(part.string()) != sha256) {
        fs::remove(part, ec);
        return "the file is not the one the website built";
    }
    fs::rename(part, target, ec);
    return ec ? "rename failed: " + ec.message() : "";
}

bool Run(sqlite3* db, const char* sql, const std::vector<std::string>& text, int64_t number = 0) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    int col = 1;
    for (const auto& s : text) sqlite3_bind_text(stmt, col++, s.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_bind_parameter_count(stmt) >= col) sqlite3_bind_int64(stmt, col, number);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}

// Copies the base map's settings under the new name. Safe to repeat.
bool RegisterMap(const Test& t) {
    sqlite3* db = Database::GetConnection();
    if (!db || sqlite3_exec(db, "SAVEPOINT custom_map", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    const std::vector<std::string> names = {t.map_name, t.base_map};
    const bool ok =
        Run(db, "INSERT OR REPLACE INTO ga_custom_maps (map_name, base_map, sha256, author_user_id) VALUES (?1, ?2, ?3, ?4)",
            {t.map_name, t.base_map, t.sha256}, t.user_id) &&
        Run(db,
            "INSERT INTO map_game_info (map_game_id, map_name, game_class, gameplay_type_value_id, friendly_name_msg_id, "
            "       entry_background_image_res_id, mission_time_secs, is_pvp, overtime_secs, allow_overtime) "
            "SELECT (SELECT MAX(MAX(map_game_id), 300000) FROM map_game_info) + ROW_NUMBER() OVER (ORDER BY map_game_id), "
            "       ?1, game_class, gameplay_type_value_id, friendly_name_msg_id, "
            "       entry_background_image_res_id, mission_time_secs, is_pvp, overtime_secs, allow_overtime "
            "  FROM map_game_info WHERE map_name = ?2 COLLATE NOCASE "
            "   AND NOT EXISTS (SELECT 1 FROM map_game_info WHERE map_name = ?1)", names) &&
        Run(db,
            "INSERT INTO map_object_config (map_object_id, column_name, value, variant_group, variant_id, weight, map_name) "
            "SELECT map_object_id, column_name, value, variant_group, variant_id, weight, ?1 "
            "  FROM map_object_config WHERE map_name = ?2 COLLATE NOCASE "
            "   AND NOT EXISTS (SELECT 1 FROM map_object_config WHERE map_name = ?1)", names);
    if (!ok) {
        Logger::Log("custom-maps", "[CustomMaps] could not register %s: %s\n", t.map_name.c_str(), sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK TO custom_map", nullptr, nullptr, nullptr);
    }
    sqlite3_exec(db, "RELEASE custom_map", nullptr, nullptr, nullptr);
    if (ok) MapGameInfo::Init();
    return ok;
}

bool Invite(int64_t user_id, const Test& t, int task_force) {
    const auto session = PlayerSessionStore::GetByUserId(user_id);
    if (!session || session->selected_character_id == 0) return false;
    MatchmakingService::RemovePlayer(session->session_guid);   // no second invite from a queue
    TcpSession::DeliverMatchInvitation(session->session_guid, t.instance_id, t.game_mode, task_force);
    return true;
}

void Watch(const std::shared_ptr<Test>& t) {
    t->timer = std::make_shared<asio::steady_timer>(*g_io);
    t->timer->expires_after(std::chrono::seconds(1));
    t->timer->async_wait([t](std::error_code ec) {
        if (ec || !t->Active()) return;
        const auto inst = InstanceRegistry::GetInstanceById(t->instance_id);
        const bool stopped = !inst || inst->state == "STOPPED";
        if (t->state == "ready") {
            if (stopped) {
                t->state = "ended";
                return;
            }
        } else if (stopped) {
            Fail(*t, "The match stopped while it was starting. The map may be broken.", "instance stopped");
            return;
        } else if (inst->state == "READY") {
            t->state = "ready";
            if (!Invite(t->user_id, *t, t->task_force))
                t->error = "The match is running, but you're not in the game. Log in and press Join.";
        } else if (++t->waited > kStartSeconds) {
            NodeControl::Stop(*inst, "custom map test start timeout");
            InstanceRegistry::MarkStopped(t->instance_id);
            Fail(*t, "The match took too long to start.", "timeout");
            return;
        }
        Watch(t);
    });
}

void StartInstance(const std::shared_ptr<Test>& t) {
    const auto port = NodeControl::AllocatePort(*g_cfg);
    if (!port) {
        Fail(*t, "The server has no room for another match right now.", "no UDP ports");
        return;
    }
    // queue_id 0: no queue, no rating.
    t->instance_id = InstanceRegistry::InsertStarting(t->map_name, t->game_mode, *port, 0, /*is_home_map=*/false);
    SpawnRequest req;
    req.map_name            = t->map_name;
    req.game_mode           = t->game_mode;
    req.udp_port            = *port;
    req.instance_id         = t->instance_id;
    req.difficulty_type     = t->difficulty ? eDifficulty::Id : eDifficulty::Default;
    req.difficulty_value_id = t->difficulty;
    req.match_seed          = InstanceRegistry::GetMatchSeed(t->instance_id);
    const SpawnOutcome spawned = NodeControl::Spawn(*g_cfg, req);
    if (!spawned.dispatched) {
        InstanceRegistry::MarkStopped(t->instance_id);
        Fail(*t, "The match could not be started.", spawned.error);
        return;
    }
    if (spawned.pid > 0) InstanceRegistry::UpdatePid(t->instance_id, spawned.pid);
    Logger::Log("custom-maps", "[CustomMaps] user=%lld tests %s mode=%s difficulty=%u instance=%lld\n",
        (long long)t->user_id, t->map_name.c_str(), t->game_mode.c_str(), t->difficulty, (long long)t->instance_id);
    t->state = "starting";
    Watch(t);
}

bool KnownGameMode(const std::string& mode) {
    sqlite3* db = Database::GetConnection();
    sqlite3_stmt* stmt = nullptr;
    if (!db || sqlite3_prepare_v2(db,
            "SELECT 1 FROM map_game_info WHERE game_class = ? "
            "AND game_class NOT IN ('TgGame.TgGame_City', 'TgGame.TgGame_OpenWorldPVE') LIMIT 1",
            -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, mode.c_str(), -1, SQLITE_TRANSIENT);
    const bool known = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return known;
}

nlohmann::json Describe(const Test& t) {
    int players = 0;
    if (t.state == "ready") {
        if (const auto inst = InstanceRegistry::GetInstanceById(t.instance_id)) players = inst->player_count;
    }
    return {{"user_id", t.user_id}, {"player", t.player}, {"map_name", t.map_name}, {"game_mode", t.game_mode},
            {"difficulty", t.difficulty}, {"instance_id", t.instance_id}, {"state", t.state},
            {"error", t.error}, {"players", players}};
}

CustomMaps::Reply StartTest(int64_t user_id, const nlohmann::json& body) {
    if (g_cfg->custom_maps_source.empty()) return Refuse(503, "Playtests are not set up on the game server.");
    const auto session = PlayerSessionStore::GetByUserId(user_id);
    if (!session || session->selected_character_id == 0)
        return Refuse(409, "Log in to the game and pick a character first.");
    size_t active = 0;
    for (const auto& [owner, t] : g_tests) {
        if (!t->Active()) continue;
        if (owner == user_id) return Refuse(409, "You already have a playtest running.");
        ++active;
    }
    if (active >= kMaxTests) return Refuse(409, "Two playtests are running already. Try again when one ends.");

    auto t = std::make_shared<Test>();
    t->user_id    = user_id;
    t->player     = session->player_name;
    t->map_name   = body.value("map_name", std::string());
    t->base_map   = body.value("base_map", std::string());
    t->sha256     = body.value("sha256", std::string());
    t->game_mode  = body.value("game_mode", std::string());
    t->difficulty = body.value("difficulty", 0u);
    t->task_force = body.value("task_force", 1) == 2 ? 2 : 1;
    if (t->map_name.rfind("CM_", 0) != 0 || !OnlyNameCharacters(t->map_name) || !OnlyNameCharacters(t->base_map) ||
        t->sha256.size() != 64 || !KnownGameMode(t->game_mode))
        return Refuse(400, "This playtest request is not valid.");

    t->state = "installing";
    g_tests[user_id] = t;
    const fs::path source = fs::path(g_cfg->custom_maps_source) / (t->map_name + ".ut3");
    const fs::path target = fs::path(g_cfg->game_binary).parent_path().parent_path() /
        "tggame" / "CookedPC" / "Maps" / "Custom" / (t->map_name + ".ut3");
    std::thread([t, source, target, sha256 = t->sha256] {
        std::string problem;
        try {
            problem = InstallFile(source, target, sha256);
        } catch (const std::exception& e) {
            problem = e.what();
        }
        asio::post(*g_io, [t, problem] {
            if (t->state != "installing") return;   // stopped meanwhile
            if (!problem.empty()) Fail(*t, "The map could not be installed on the game server.", problem);
            else if (!RegisterMap(*t)) Fail(*t, "The map could not be installed on the game server.", "database");
            else StartInstance(t);
        });
    }).detach();
    return {200, {{"ok", true}}};
}

}  // namespace

void CustomMaps::Init(asio::io_context* io, const ControlServerConfig* cfg) {
    g_io  = io;
    g_cfg = cfg;
}

std::optional<CustomMaps::Reply> CustomMaps::Handle(const std::string& path, const nlohmann::json& body) {
    if (!g_io || !g_cfg) return Refuse(503, "Playtests are not available.");
    try {
        if (path == "/map/tests") {
            nlohmann::json tests = nlohmann::json::array();
            for (const auto& [owner, t] : g_tests) tests.push_back(Describe(*t));
            return Reply{200, {{"tests", tests}}};
        }

        const int64_t user_id = body.value("user_id", static_cast<int64_t>(0));
        if (user_id <= 0) return Refuse(400, "missing user_id");

        if (path == "/map/test") return StartTest(user_id, body);

        if (path == "/map/join") {
            const int64_t instance_id = body.value("instance_id", static_cast<int64_t>(0));
            for (const auto& [owner, t] : g_tests) {
                if (t->state != "ready" || t->instance_id != instance_id) continue;
                if (!Invite(user_id, *t, body.value("task_force", 1) == 2 ? 2 : 1))
                    return Refuse(409, "Log in to the game and pick a character first.");
                if (owner == user_id) t->error.clear();
                return Reply{200, {{"ok", true}}};
            }
            return Refuse(404, "That playtest is not running any more.");
        }

        if (path == "/map/stop") {
            const auto it = g_tests.find(user_id);
            if (it == g_tests.end() || !it->second->Active()) return Reply{200, {{"ok", true}}};
            const auto t = it->second;
            t->state = "ended";
            if (const auto inst = InstanceRegistry::GetInstanceById(t->instance_id)) {
                if (t->instance_id != 0 && inst->state != "STOPPED") {
                    NodeControl::Stop(*inst, "custom map test stopped by its owner");
                    InstanceRegistry::MarkStopped(t->instance_id);
                }
            }
            return Reply{200, {{"ok", true}}};
        }
    } catch (const nlohmann::json::exception&) {
        return Refuse(400, "This request is not valid.");
    }
    return std::nullopt;
}
