-- 179: which point an objective event is about, and corrected capture totals.
--
-- detail holds the objective id, which every checkpoint of a push map shares.
-- NULL = recorded before this column existed, when captures were polled: those
-- rows count a defender bar reset as a capture, and on push maps repeat on
-- almost every stats tick.
ALTER TABLE ga_match_events ADD COLUMN objective_point INTEGER;

-- Breach and the two-point theft maps: only the attackers' rows were captures.
-- Push maps: the real captures cannot be told apart, so the total is cleared.
-- "instance_id <> 0" is required: the index on ga_instances.instance_id is
-- partial on it, and without it every event scans the whole table.
CREATE TEMP TABLE capture_totals (
    instance_id  INTEGER NOT NULL,
    character_id INTEGER NOT NULL,
    captures     INTEGER NOT NULL,
    PRIMARY KEY (instance_id, character_id));

INSERT INTO capture_totals (instance_id, character_id, captures)
SELECT e.instance_id, e.actor_character_id, COUNT(*)
  FROM ga_match_events e
 CROSS JOIN ga_instances i
 WHERE i.instance_id = e.instance_id
   AND i.instance_id <> 0
   AND e.event_type = 'OBJECTIVE_CAPTURED'
   AND e.actor_task_force = 1
   AND e.actor_character_id IS NOT NULL
   AND (i.game_mode <> 'TgGame.TgGame_Escort' OR i.map_name LIKE '%Theft%')
 GROUP BY e.instance_id, e.actor_character_id;

UPDATE ga_match_player_stats
   SET objective_captures = COALESCE((
        SELECT c.captures
          FROM capture_totals c
         WHERE c.instance_id = ga_match_player_stats.instance_id
           AND c.character_id = ga_match_player_stats.character_id
           AND ga_match_player_stats.task_force = 1), 0)
 WHERE objective_captures <> 0;

DROP TABLE capture_totals;
