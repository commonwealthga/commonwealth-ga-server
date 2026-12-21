-- 178: community events (website-managed captain drafts).
--
-- The control server owns this state; the website only relays through the
-- loopback settings API. team_slot on a signup: NULL = unpicked pool,
-- 1 / 2 = a team, 3 = bench (sitting out). A captain occupies their own team
-- slot with pick_seq = 0.
CREATE TABLE IF NOT EXISTS ga_events (
    id                 INTEGER PRIMARY KEY AUTOINCREMENT,
    token              TEXT    NOT NULL UNIQUE,
    kind               TEXT    NOT NULL DEFAULT 'captain_draft',
    title              TEXT    NOT NULL DEFAULT '',
    queue_id           INTEGER NOT NULL,
    creator_user_id    INTEGER NOT NULL,
    state              TEXT    NOT NULL DEFAULT 'open',      -- open | picking | ended
    first_pick_slot    INTEGER NOT NULL DEFAULT 1,
    pick_order         TEXT    NOT NULL DEFAULT 'alternating',
    map_mode           TEXT    NOT NULL DEFAULT 'rotation',  -- rotation | random
    pinned_map_game_id INTEGER,
    next_map_index     INTEGER NOT NULL DEFAULT 0,
    rev                INTEGER NOT NULL DEFAULT 1,
    created_at         INTEGER NOT NULL,
    last_activity_at   INTEGER NOT NULL,
    last_game_ended_at INTEGER NOT NULL DEFAULT 0,
    ended_at           INTEGER NOT NULL DEFAULT 0,
    ended_reason       TEXT    NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_ga_events_active ON ga_events(state);

CREATE TABLE IF NOT EXISTS ga_event_organizers (
    event_id INTEGER NOT NULL,
    user_id  INTEGER NOT NULL,
    PRIMARY KEY (event_id, user_id)
);

CREATE TABLE IF NOT EXISTS ga_event_signups (
    event_id     INTEGER NOT NULL,
    user_id      INTEGER NOT NULL,
    classes_mask INTEGER NOT NULL DEFAULT 0,
    point_tank   INTEGER NOT NULL DEFAULT 0,
    paingunner   INTEGER NOT NULL DEFAULT 0,
    team_slot    INTEGER,
    pick_seq     INTEGER NOT NULL DEFAULT 0,
    signed_up_at INTEGER NOT NULL,
    PRIMARY KEY (event_id, user_id)
);
CREATE INDEX IF NOT EXISTS idx_ga_event_signups_user ON ga_event_signups(user_id);

CREATE TABLE IF NOT EXISTS ga_event_captains (
    event_id INTEGER NOT NULL,
    slot     INTEGER NOT NULL,
    user_id  INTEGER NOT NULL,
    PRIMARY KEY (event_id, slot)
);

CREATE TABLE IF NOT EXISTS ga_event_maps (
    event_id    INTEGER NOT NULL,
    position    INTEGER NOT NULL,
    map_game_id INTEGER NOT NULL,
    PRIMARY KEY (event_id, position)
);

CREATE TABLE IF NOT EXISTS ga_event_matches (
    event_id    INTEGER NOT NULL,
    instance_id INTEGER NOT NULL,
    map_game_id INTEGER NOT NULL DEFAULT 0,
    started_at  INTEGER NOT NULL,
    ended_at    INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (event_id, instance_id)
);
CREATE INDEX IF NOT EXISTS idx_ga_event_matches_instance ON ga_event_matches(instance_id);

-- What a player ticked last time; pre-fills their next signup.
CREATE TABLE IF NOT EXISTS ga_user_event_prefs (
    user_id      INTEGER PRIMARY KEY,
    classes_mask INTEGER NOT NULL DEFAULT 0,
    point_tank   INTEGER NOT NULL DEFAULT 0,
    paingunner   INTEGER NOT NULL DEFAULT 0
);

-- Which queues can host an event, and as which kind. Data, not code, so a new
-- mode opts in with a migration.
ALTER TABLE ga_queues ADD COLUMN event_kind TEXT DEFAULT NULL;
UPDATE ga_queues SET event_kind = 'captain_draft' WHERE queue_id = 7;
