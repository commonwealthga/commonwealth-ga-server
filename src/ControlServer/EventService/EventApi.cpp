#include "src/ControlServer/EventService/EventApi.hpp"

#include "src/ControlServer/EventService/EventDraft.hpp"
#include "src/ControlServer/EventService/EventService.hpp"
#include "src/ControlServer/EventService/EventStore.hpp"
#include "src/ControlServer/Logger.hpp"
#include "src/ControlServer/PlayerSessionStore/PlayerSessionStore.hpp"

namespace EventApi {
namespace {

using nlohmann::json;
using Result = EventService::Result;

Reply Error(int status, const std::string& code, const std::string& message) {
    return {status, json{{"error", code}, {"message", message}}};
}

Reply FromResult(const Result& r) {
    return Error(r.status, r.code, r.message);
}

json Snapshot(const evs::Event& ev) {
    json out;
    out["token"] = ev.token;
    out["title"] = ev.title;
    out["kind"] = ev.kind;
    out["state"] = ev.state;
    out["queue_id"] = ev.queue_id;
    out["rev"] = ev.rev;
    out["created_at"] = ev.created_at;
    out["creator_user_id"] = ev.creator_user_id;
    out["ended_at"] = ev.ended_at;
    out["ended_reason"] = ev.ended_reason;
    out["first_pick_slot"] = ev.first_pick_slot;
    out["map_mode"] = ev.map_mode;
    out["pinned_map_game_id"] = ev.pinned_map_game_id != 0 ? json(ev.pinned_map_game_id) : json(nullptr);
    out["team_cap"] = EventService::TeamCap(ev.queue_id);
    out["organizers"] = evs::Organizers(ev.id);

    const int64_t c1 = evs::Captain(ev.id, 1);
    const int64_t c2 = evs::Captain(ev.id, 2);
    out["captains"] = json{{"1", c1 != 0 ? json(c1) : json(nullptr)},
                           {"2", c2 != 0 ? json(c2) : json(nullptr)}};

    json players = json::array();
    std::vector<evd::Player> draft;
    for (const auto& s : evs::Signups(ev.id)) {
        const auto sess = PlayerSessionStore::GetByUserId(s.user_id);
        players.push_back({
            {"user_id", s.user_id},
            {"classes_mask", s.classes_mask},
            {"point_tank", s.point_tank},
            {"paingunner", s.paingunner},
            {"slot", s.slot},
            {"pick_seq", s.pick_seq},
            {"assigned_class", s.assigned_class},
            {"online", sess.has_value()},
            {"profile_id", sess ? sess->selected_profile_id : 0},
        });
        draft.push_back({s.user_id, s.slot, s.pick_seq,
                         (s.user_id == c1 && s.slot == 1) || (s.user_id == c2 && s.slot == 2)});
    }
    out["players"] = players;

    // Most recent pick: the non-captain team member with the highest pick_seq.
    out["last_pick"] = nullptr;
    const evd::Player* last = nullptr;
    for (const auto& p : draft)
        if ((p.slot == 1 || p.slot == 2) && !p.captain && p.pick_seq > 0 &&
            (!last || p.pick_seq > last->pick_seq))
            last = &p;
    if (last) {
        const int64_t by = last->slot == 1 ? c1 : c2;
        out["last_pick"] = json{{"user_id", last->user_id}, {"slot", last->slot},
                                {"by", by != 0 ? json(by) : json(nullptr)}};
    }

    out["maps"] = evs::Maps(ev.id);
    // Position of the map the rotation plays next.
    {
        const auto n = (int)evs::Maps(ev.id).size();
        out["next_map_index"] = n > 0 ? ev.next_map_index % n : 0;
    }
    json matches = json::array();
    for (const auto& m : evs::Matches(ev.id))
        matches.push_back({{"instance_id", m.instance_id}, {"map_game_id", m.map_game_id},
                           {"started_at", m.started_at}, {"ended_at", m.ended_at}});
    out["matches"] = matches;
    return out;
}

// Result of a mutation -> the fresh snapshot, or the error.
Reply Mutated(const Result& r, const std::string& token) {
    if (!r.ok) return FromResult(r);
    const auto ev = evs::FindByToken(token);
    if (!ev) return Error(404, "not_found", "That event doesn't exist.");
    return {200, json{{"ok", true}, {"event", Snapshot(*ev)}}};
}

}  // namespace

std::optional<Reply> Handle(const std::string& path, const nlohmann::json& body) {
    if (path.rfind("/event/", 0) != 0) return std::nullopt;

    try {
        std::lock_guard<std::recursive_mutex> lock(EventService::Mutex());
        const std::string token = body.value("token", std::string());
        const int64_t user = body.value("user_id", static_cast<int64_t>(0));

        if (path == "/event/queues") {
            json queues = json::array();
            for (const auto& q : evs::EventQueues())
                queues.push_back({{"queue_id", q.queue_id}, {"name_msg_id", q.name_msg_id},
                                  {"kind", q.kind}, {"team_cap", EventService::TeamCap(q.queue_id)}});
            return Reply{200, json{{"queues", queues}}};
        }

        if (path == "/event/create") {
            std::string new_token;
            const auto r = EventService::Create(user, body.value("title", std::string()),
                                                body.value("queue_id", 0), new_token);
            if (!r.ok) return FromResult(r);
            return Reply{200, json{{"ok", true}, {"token", new_token}}};
        }

        if (path == "/event/prefs") {
            if (user <= 0) return Error(403, "forbidden", "Sign in first.");
            const auto p = evs::GetPrefs(user);
            return Reply{200, json{{"classes_mask", p.classes_mask}, {"point_tank", p.point_tank},
                                   {"paingunner", p.paingunner}}};
        }

        if (token.empty()) return Error(400, "missing_token", "Missing event token.");

        if (path == "/event/get") {
            const auto ev = evs::FindByToken(token);
            if (!ev) return Error(404, "not_found", "That event doesn't exist.");
            const int64_t since = body.value("since", static_cast<int64_t>(-1));
            if (since == ev->rev) return Reply{200, json{{"unchanged", true}, {"rev", ev->rev}}};
            return Reply{200, Snapshot(*ev)};
        }

        if (path == "/event/signup")
            return Mutated(EventService::Signup(token, user, body.value("classes_mask", 0),
                                                body.value("point_tank", false),
                                                body.value("paingunner", false)), token);
        if (path == "/event/withdraw")
            return Mutated(EventService::Withdraw(token, user,
                               body.value("target_user_id", user)), token);
        if (path == "/event/captain")
            return Mutated(EventService::SetCaptain(token, user, body.value("slot", 0),
                               body.value("captain", static_cast<int64_t>(0))), token);
        if (path == "/event/move")
            return Mutated(EventService::Move(token, user,
                               body.value("target_user_id", static_cast<int64_t>(0)),
                               body.value("bucket", -1)), token);
        if (path == "/event/assign")
            return Mutated(EventService::Assign(token, user,
                               body.value("target_user_id", static_cast<int64_t>(0)),
                               body.value("assigned_class", -1)), token);
        if (path == "/event/reset")
            return Mutated(EventService::Reset(token, user, body.value("what", std::string())), token);
        if (path == "/event/organizers")
            return Mutated(EventService::Organizer(token, user,
                               body.value("target_user_id", static_cast<int64_t>(0)),
                               body.value("add", true)), token);
        if (path == "/event/end")
            return Mutated(EventService::End(token, user), token);

        if (path == "/event/settings") {
            EventService::SettingsPatch patch;
            if (body.contains("title") && body["title"].is_string()) patch.title = body["title"].get<std::string>();
            if (body.contains("queue_id") && body["queue_id"].is_number_integer()) patch.queue_id = body["queue_id"].get<int>();
            if (body.contains("map_mode") && body["map_mode"].is_string()) patch.map_mode = body["map_mode"].get<std::string>();
            if (body.contains("first_pick") && body["first_pick"].is_number_integer()) patch.first_pick = body["first_pick"].get<int>();
            if (body.contains("pin_map")) {
                if (body["pin_map"].is_null()) patch.pin_map = 0;
                else if (body["pin_map"].is_number_integer()) patch.pin_map = body["pin_map"].get<int64_t>();
            }
            if (body.contains("maps") && body["maps"].is_array()) {
                std::vector<int> maps;
                for (const auto& m : body["maps"])
                    if (m.is_number_integer()) maps.push_back(m.get<int>());
                patch.maps = std::move(maps);
            }
            return Mutated(EventService::Settings(token, user, patch), token);
        }
    } catch (const std::exception& e) {
        Logger::Log("event", "[event] bad request on %s: %s\n", path.c_str(), e.what());
        return Error(400, "bad_request", "Malformed request.");
    }
    return Error(404, "unknown_route", "Unknown event route.");
}

}  // namespace EventApi
