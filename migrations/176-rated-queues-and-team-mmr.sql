-- 176: rating is a property of the QUEUE, and a third MMR engine.
--
-- The MMR services used to decide "is this match rated" by asking whether the
-- map is a PvP map (map_game_info.is_pvp). That conflated two different
-- questions. is_pvp says what kind of match the map hosts, which the game client
-- needs. Whether the result feeds the rating chain is an operator decision about
-- the queue the match was spawned from: organized 1v1 games have their teams
-- hand-picked and are routinely lopsided, so rating them poisons the pool merc
-- games draw from. is_rated says so directly, per queue, without touching the
-- map table.
--
-- Default 0: a queue rates only if someone says it does. merc (queue_id 2) is
-- the one competitive queue.
ALTER TABLE ga_queues ADD COLUMN is_rated INTEGER NOT NULL DEFAULT 0;
UPDATE ga_queues SET is_rated = 1 WHERE queue_id = 2;

-- Third engine: team-awarded Elo. Same shape as ga_wl_mmr_history (the two
-- engines answer different questions but store identical rows), kept in its own
-- table so switching the active engine never requires a reseed of the others.
CREATE TABLE IF NOT EXISTS ga_team_mmr_history (
    user_id     INTEGER,
    class_name  TEXT,
    instance_id INTEGER,
    played_at   INTEGER,
    mmr_before  REAL,
    mmr_after   REAL,
    PRIMARY KEY (user_id, class_name, instance_id)
);

CREATE TABLE IF NOT EXISTS ga_team_mmr_processed (
    instance_id INTEGER PRIMARY KEY,
    played_at   INTEGER
);
