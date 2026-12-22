#pragma once

#include "src/pch.hpp"

struct TeamsData {
	ATgRepInfo_TaskForce* Attackers;
	ATgRepInfo_TaskForce* Defenders;
	// Non-owning provenance only. Invalidate on travel and disconnect.
	FTGTEAM_ENTRY* rosterBuffers[2] = {};
	void InvalidateRosters() { rosterBuffers[0] = rosterBuffers[1] = nullptr; }
	
	ATgDeploy_Beacon* BeaconAttackers = nullptr;
	ATgDeploy_Beacon* BeaconDefenders = nullptr;

	ATgDeploy_BeaconEntrance* BeaconEntranceAttackers = nullptr;
	ATgDeploy_BeaconEntrance* BeaconEntranceDefenders = nullptr;
};

extern TeamsData GTeamsData;
