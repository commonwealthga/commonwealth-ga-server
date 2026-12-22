-- 180: the class a captain or organizer wants a signed-up player to take.
-- One class bit of classes_mask's encoding (1, 2, 4, 8); 0 = none assigned.
ALTER TABLE ga_event_signups ADD COLUMN assigned_class INTEGER NOT NULL DEFAULT 0;
