#pragma once

// One-shot SavePackage round-trip test, driven by -mapsavetest=<MapName>.
// Loads the map package without playing it and re-saves it to
// <LogDir>\mapsave_<MapName>.ut3. Never touches CookedPC. Channel: "mapsave".
class MapSaveTest {
public:
	static void RunIfRequested();
};
