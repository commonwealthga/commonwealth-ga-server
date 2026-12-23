#pragma once
//
// CustomMaps — installs maps built by the website's map maker and runs private
// test matches on them, outside every queue. Mounted on the settings listener
// (PlayerSettingsHttpServer) under /map/*. The website has already checked that
// the player is a mapmaker and passes their ga_users.id as `user_id`.
//
//   /map/test   {user_id,map_name,base_map,sha256,game_mode,difficulty,task_force}
//   /map/join   {user_id,instance_id,task_force}
//   /map/stop   {user_id}
//   /map/tests  {}            -> {tests:[{user_id,player,map_name,state,...}]}
//
// All calls run on the io thread; only the file copy runs elsewhere.
//
#include <asio.hpp>
#include <optional>
#include <string>

#include "lib/nlohmann/json.hpp"

struct ControlServerConfig;

class CustomMaps {
public:
    struct Reply {
        int status;
        nlohmann::json body;
    };

    static void Init(asio::io_context* io, const ControlServerConfig* cfg);

    // nullopt = unknown path.
    static std::optional<Reply> Handle(const std::string& path, const nlohmann::json& body);
};
