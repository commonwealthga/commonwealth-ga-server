#include "src/ControlServer/MatchmakingService/Rules/VersusSidesRule.hpp"
#include "src/ControlServer/MatchmakingService/RuleSupport.hpp"

using mm::PartiesByWaitAsc;

std::optional<MatchResult> VersusSidesRule::Evaluate(
    const std::vector<QueuedParty>& parties,
    const std::vector<RunningInstance>& /*instances*/) {
    // A side IS a party; never join an existing instance. `instances` unused.

    if (parties.size() < 2) return std::nullopt;  // need two sides

    // Event sides pair only with the other side of their own event; everyone
    // else pairs only among plain parties. The two groups never mix.
    std::vector<QueuedParty> plain;
    std::vector<QueuedParty> events;
    for (const auto& p : parties) (p.event_id == 0 ? plain : events).push_back(p);

    const QueuedParty* a = nullptr;
    const QueuedParty* b = nullptr;
    int64_t event_id = 0;

    auto ordered_events = PartiesByWaitAsc(events);
    for (size_t i = 0; i < ordered_events.size() && !b; ++i) {
        for (size_t j = i + 1; j < ordered_events.size(); ++j) {
            const QueuedParty* x = ordered_events[i];
            const QueuedParty* y = ordered_events[j];
            if (x->event_id != y->event_id || x->event_side == y->event_side) continue;
            // Event side 1 is always TF1, side 2 always TF2.
            a = x->event_side == 1 ? x : y;
            b = x->event_side == 1 ? y : x;
            event_id = x->event_id;
            break;
        }
    }

    if (!b) {
        if (plain.size() < 2) return std::nullopt;
        auto ordered = PartiesByWaitAsc(plain);
        a = ordered[0];  // longest-waiting -> TF1
        b = ordered[1];  // next           -> TF2
    }

    MatchResult r;
    r.event_id        = event_id;
    r.access_mode     = AccessMode::PartyLocked;
    r.owner_party_ids = {a->party_id, b->party_id};

    auto place = [&](const QueuedParty* p, int tf) {
        r.consumed_party_ids.push_back(p->party_id);
        for (const auto& m : p->members) {
            r.session_guids.push_back(m.session_guid);
            r.task_force_assignments[m.session_guid] = tf;
            r.profile_ids[m.session_guid] = m.profile_id;
        }
    };
    place(a, 1);
    place(b, 2);
    // map/mode left empty -> orchestrator fills from the event (event_id != 0)
    // or from the queue's pool by session count.
    return r;
}
