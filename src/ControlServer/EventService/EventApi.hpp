#pragma once
//
// EventApi — JSON surface of EventService, mounted on the loopback settings
// listener (PlayerSettingsHttpServer) under /event/*. Every route is POST with
// a JSON body; the caller (the website) has already authenticated the player and
// passes their ga_users.id as `user_id`. Authorization is decided in
// EventService, never here.
//
//   /event/queues                                   event-capable queues
//   /event/create    {user_id,title,queue_id}       -> {token}
//   /event/get       {token,since?}                 -> snapshot | {unchanged,rev}
//   /event/prefs     {user_id}                      -> remembered signup choices
//   /event/signup    {token,user_id,classes_mask,point_tank,paingunner}
//   /event/withdraw  {token,user_id,target_user_id?}
//   /event/captain   {token,user_id,slot,captain}   (captain 0 clears the slot)
//   /event/move      {token,user_id,target_user_id,bucket}   bucket 0 pool,1,2,3 bench
//   /event/assign    {token,user_id,target_user_id,assigned_class}   class bit, 0 clears
//   /event/reset     {token,user_id,what:"picks"|"captains"}
//   /event/settings  {token,user_id,title?,queue_id?,map_mode?,maps?,pin_map?,first_pick?}
//   /event/organizers {token,user_id,target_user_id,add}
//   /event/end       {token,user_id}
//
// Mutations answer {"ok":true,"event":<snapshot>}; failures answer
// {"error":"<code>","message":"..."} with 400/403/404/409.
//
#include <optional>
#include <string>

#include "lib/nlohmann/json.hpp"

namespace EventApi {

struct Reply {
    int status = 200;
    nlohmann::json body;
};

// nullopt when `path` is not an /event/ route.
std::optional<Reply> Handle(const std::string& path, const nlohmann::json& body);

}  // namespace EventApi
