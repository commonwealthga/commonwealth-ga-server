-- Maps made with the website's map maker and installed in CookedPC/Maps/Custom.
-- Their settings are copies of the base map's rows, under the new map name.
CREATE TABLE IF NOT EXISTS ga_custom_maps (
    map_name       TEXT PRIMARY KEY,
    base_map       TEXT NOT NULL,
    sha256         TEXT NOT NULL,
    author_user_id INTEGER NOT NULL,
    installed_at   INTEGER NOT NULL DEFAULT (strftime('%s','now'))
);
