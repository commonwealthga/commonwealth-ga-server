-- Group IDs can repeat. Preserve the capture rows and their individual effects.
CREATE INDEX IF NOT EXISTS ix_ga_eg_group ON asm_data_set_effect_groups(effect_group_id);
CREATE INDEX IF NOT EXISTS ix_ga_effect_group ON asm_data_set_effects(effect_group_id);
CREATE INDEX IF NOT EXISTS ix_ga_deg_device ON asm_data_set_device_effect_groups(device_id);
