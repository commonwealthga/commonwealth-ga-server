#pragma once

// One-shot SavePackage round-trip test, driven by -mapsavetest=<MapName>.
// Loads the map package without playing it and re-saves it to
// <LogDir>\mapsave_<MapName>.ut3. Never touches CookedPC. Channel: "mapsave".
// With -mapplace=<file from tools/udk-maps/convert_map.py> it first adds the
// listed actors and saves to mapsave_<MapName>_placed.ut3 instead.
class MapSaveTest {
public:
	static void RunIfRequested();
};
